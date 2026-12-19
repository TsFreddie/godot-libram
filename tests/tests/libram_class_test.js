export default class TestNode extends Node2D {
  static properties = {
    speed: { type: "float", default: 60, hint: "range", hint_string: "0,200,1" },
    label: { type: "String", default: "js-node" },
  };

  static signals = {
    hit: {},
  };

  _ready() {
    console.log("[js] class ready name=" + this.name + " speed=" + this.speed + " label=" + this.label);
    this.set_meta("js_ready", true);
    this.emit_signal("hit");
  }

  _process(delta) {
    const p = this.position;
    this.position = godot.Vector2(p.x + this.speed * delta, p.y);
  }
}
