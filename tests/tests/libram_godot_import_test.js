import { Node, Node2D, Vector2, Engine } from "godot";

export default class TestNode extends Node2D {
  static properties = {
    result: { type: "String", default: "none" },
  };

  _ready() {
    this.position = Vector2(2, 3);
    this.result = Engine.get_version_info().major + ":" + Node.name;
    console.log("[js] godot module result=" + this.result);
  }
}
