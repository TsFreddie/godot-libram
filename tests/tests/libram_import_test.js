import { ANSWER, add } from "./js_lib.js";
import { ANSWER as ANSWER_RES } from "res://tests/js_lib.js";
import Helper from "./js_lib.js";

export default class ImportTest extends Node {
  static properties = {
    result: { type: "String", default: "none" },
  };

  _ready() {
    this.result = String(add(ANSWER, ANSWER_RES)) + ":" + Helper.greet();
    console.log("[js] import result=" + this.result);
  }
}
