export default class TestNode extends Node {
  static properties = {
    note: { type: "String", default: "hello" },
  };

  _ready() {
    console.log("[js] Node class ready note=" + this.note);
    this.set_meta("node_class_ready", true);
  }
}
