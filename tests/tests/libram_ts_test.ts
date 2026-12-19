import { tool, bind, Node } from "godot";
import { TS_VALUE, ts_add } from "./libram_ts_lib.ts";

@tool
export default class TSTest extends Node {
  @bind({
    type: "float",
    default: 60,
    hint: "range",
    hint_string: "0,200,1",
  })
  speed: number = 60;

  @bind
  private count: number = 0;

  readonly test_signal = godot.signal<(value: string) => void>();

  _ready(): void {
    this.set_meta("ts_ready", true);
    this.set_meta("ts_value", ts_add(TS_VALUE, 1));
    const node = new godot.Node();
    this.set_meta("ts_instanceof_node", node instanceof godot.Node);
    this.set_meta("ts_instanceof_control", node instanceof godot.Control);
    node.free();
    const node2d = new godot.Node2D();
    this.set_meta("ts_instanceof_node2d_node", node2d instanceof godot.Node);
    node2d.free();
    console.log("[ts] ready speed=" + this.speed + " value=" + this.get_meta("ts_value"));
    const values: string[] = [];
    const listener = (value: string) => { values.push(value); };
    this.test_signal.connect(listener);
    this.set_meta("ts_signal_connected", this.test_signal.is_connected(listener));
    this.test_signal.emit("from ts");
    this.set_meta("ts_signal_js_values", values.join(","));
    this.test_signal.disconnect(listener);
  }

  double_speed(): number {
    return this.speed * 2;
  }
}
