import BaseNode from "./js_base.js";

export default class ChildNode extends BaseNode {
  _ready() {
    super._ready();
    this.set_meta("child_ready", true);
  }
}
