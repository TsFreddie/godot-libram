import { createRenderer } from 'svelte/renderer';

type TextNode = { type: "text"; text: string };
type CommentNode = { type: "comment"; text: string };

type RendererNodes = {
	fragment: godot.Node;
	element: godot.Control;
	text: TextNode;
	comment: CommentNode;
};

type RendererNode = RendererNodes[keyof RendererNodes];
type NodeType = keyof RendererNodes;

const textNodes = new WeakSet<object>();
const commentNodes = new WeakSet<object>();
const listenersByNode = new WeakMap<object, Map<string, Set<any>>>();
const childrenByNode = new WeakMap<object, RendererNode[]>();
const parentByNode = new WeakMap<object, RendererNode | null>();
const attrsByNode = new WeakMap<object, Set<string>>();

function attrsOf(node: object): Set<string> {
	let set = attrsByNode.get(node);
	if (!set) {
		set = new Set();
		attrsByNode.set(node, set);
	}
	return set;
}

function childrenOf(node: object): RendererNode[] {
	let children = childrenByNode.get(node);
	if (!children) {
		children = [];
		childrenByNode.set(node, children);
	}
	return children;
}

function updateParentText(parent: RendererNode): void {
	if (!(parent instanceof godot.Node)) return;
	if (!("text" in parent)) return;
	let value = "";
	for (const child of childrenOf(parent)) {
		if (textNodes.has(child)) value += (child as TextNode).text;
	}
	parent.set("text", value);
}

function detach(node: RendererNode): void {
	const parent = parentByNode.get(node);
	if (!parent) return;
	const siblings = childrenByNode.get(parent);
	if (siblings) {
		const index = siblings.indexOf(node);
		if (index !== -1) siblings.splice(index, 1);
	}
	if (node instanceof godot.Node && parent instanceof godot.Node && node.get_parent() === parent) {
		parent.remove_child(node);
	}
	parentByNode.delete(node);
	if (textNodes.has(node)) updateParentText(parent);
}

function getNodeType(node: RendererNode): NodeType {
	if (textNodes.has(node)) return "text";
	if (commentNodes.has(node)) return "comment";
	if (node instanceof godot.Control) return "element";
	return "fragment";
}

function insertNode(parent: RendererNodes["element"] | RendererNodes["fragment"], node: RendererNode, anchor: RendererNode | null): void {
	if (getNodeType(node) === "fragment") {
		const fragment_children = childrenOf(node);
		while (fragment_children.length > 0) {
			const first = fragment_children[0];
			if (!first) break;
			insertNode(parent, first, anchor);
		}
		return;
	}

	detach(node);

	const siblings = childrenOf(parent);
	let index = siblings.length;
	if (anchor !== null) {
		const anchor_index = siblings.indexOf(anchor);
		if (anchor_index !== -1) index = anchor_index;
	}
	siblings.splice(index, 0, node);
	parentByNode.set(node, parent);

	if (node instanceof godot.Node && parent instanceof godot.Node) {
		parent.add_child(node);
		let hasGodotSiblingAfter = false;
		for (let i = index + 1; i < siblings.length; i++) {
			const sibling = siblings[i];
			if (!textNodes.has(sibling) && !commentNodes.has(sibling) && sibling instanceof godot.Node) {
				hasGodotSiblingAfter = true;
				break;
			}
		}
		if (hasGodotSiblingAfter) {
			let godot_index = 0;
			for (let i = 0; i < index; i++) {
				const sibling = siblings[i];
				if (!textNodes.has(sibling) && !commentNodes.has(sibling) && sibling instanceof godot.Node) {
					godot_index++;
				}
			}
			if (godot_index < parent.get_child_count() - 1) {
				parent.move_child(node, godot_index);
			}
		}
	}
	if (textNodes.has(node)) updateParentText(parent);
}

const godotClassesByLowerName = new Map<string, string>();
for (const name of Object.keys(godot)) {
	godotClassesByLowerName.set(name.toLowerCase(), name);
}

const ctorByTag = new Map<string, (new () => godot.Control) | null>();

function getGodotConstructor(name: string): (new () => godot.Control) | null {
	const cached = ctorByTag.get(name);
	if (cached !== undefined) return cached;
	const candidate = godotClassesByLowerName.get(name.replace(/[-_]/g, "").toLowerCase());
	let ctor: (new () => godot.Control) | null = null;
	if (candidate && godot.ClassDB.class_exists(candidate)) {
		const value = (godot as any)[candidate];
		if (typeof value === "function") ctor = value as new () => godot.Control;
	}
	ctorByTag.set(name, ctor);
	return ctor;
}

const THEME_OVERRIDE_RE = /^(theme_override_(?:styles|colors|constants|font_sizes|fonts|icons))-(.+)$/;
function normalizePropertyName(key: string): string {
	const match = THEME_OVERRIDE_RE.exec(key);
	return match ? `${match[1]}/${match[2]}` : key;
}

const renderer = createRenderer<RendererNodes>({
	createFragment() {
		return new godot.Node();
	},

	createComment(data) {
		const node: CommentNode = { type: "comment", text: data };
		commentNodes.add(node);
		return node;
	},

	createElement(name) {
		const constructor = getGodotConstructor(name);
		if (constructor !== null) return new constructor();
		return new godot.Control();
	},

	createText(data) {
		const node: TextNode = { type: "text", text: data };
		textNodes.add(node);
		return node;
	},

	getNodeType,

	getText(node) {
		if (textNodes.has(node)) return (node as TextNode).text;
		return (node as CommentNode).text ?? null;
	},

	getAttribute(element, name) {
		const prop = normalizePropertyName(name);
		if (!attrsByNode.get(element)?.has(prop)) return null;
		const value = element.get(prop);
		return value == null ? null : String(value);
	},

	setAttribute(element, key, value) {
		const prop = normalizePropertyName(key);
		if (value === undefined) {
			if (!attrsByNode.get(element)?.delete(prop)) return;
			const def = godot.ClassDB.class_get_property_default_value(element.get_class(), prop);
			element.set(prop, def);
			return;
		}
		element.set(prop, value);
		attrsOf(element).add(prop);
	},

	removeAttribute(element, name) {
		const prop = normalizePropertyName(name);
		if (!attrsByNode.get(element)?.delete(prop)) return;
		const def = godot.ClassDB.class_get_property_default_value(element.get_class(), prop);
		element.set(prop, def);
	},

	hasAttribute(element, name) {
		return attrsByNode.get(element)?.has(normalizePropertyName(name)) ?? false;
	},

	setText(node, text) {
		if (textNodes.has(node)) {
			(node as TextNode).text = text;
			const parent = parentByNode.get(node);
			if (parent) updateParentText(parent);
		} else (node as unknown as CommentNode).text = text;
	},

	getFirstChild(element) {
		return childrenOf(element)[0] ?? null;
	},

	getLastChild(element) {
		const children = childrenOf(element);
		return children[children.length - 1] ?? null;
	},

	getNextSibling(node) {
		const parent = parentByNode.get(node);
		if (!parent) return null;
		const siblings = childrenOf(parent);
		const index = siblings.indexOf(node);
		return index === -1 ? null : siblings[index + 1] ?? null;
	},

	insert(parent, node, anchor) {
		insertNode(parent, node, anchor);
	},

	remove(node) {
		detach(node);
	},

	getParent(node) {
		return parentByNode.get(node) ?? null;
	},

	addEventListener(target, type, handler, options) {
		let listeners = listenersByNode.get(target);
		if (!listeners) {
			listeners = new Map();
			listenersByNode.set(target, listeners);
		}
		let handlers = listeners.get(type);
		if (!handlers) {
			handlers = new Set();
			listeners.set(type, handlers);
		}
		if (handlers.has(handler)) return;
		handlers.add(handler);
		const signal_name = type.startsWith("_") ? type.slice(1) : type === "click" ? "pressed" : type;
		if (target.has_signal(signal_name)) target.connect(signal_name, handler);
	},

	removeEventListener(target, type, handler) {
		const listeners = listenersByNode.get(target)?.get(type);
		if (!listeners || !listeners.delete(handler)) return;
		const signal_name = type.startsWith("_") ? type.slice(1) : type === "click" ? "pressed" : type;
		if (target.has_signal(signal_name)) target.disconnect(signal_name, handler);
	},
});

export default renderer;
