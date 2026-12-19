export default class BaseNode extends Node {
  static properties = {
    base_value: { type: "String", default: "base" },
  };

  _ready() {
    this.set_meta("base_ready", true);
  }
}
