import { Node, Engine } from "godot";

export default class TestNode extends Node {
  _ready() {
    console.log("[js] imported Node ready version=" + Engine.get_version_info().major);
    this.set_meta("imported_node_ready", true);
  }
}
