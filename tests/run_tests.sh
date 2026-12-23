#!/usr/bin/env bash
set -u

cd "$(dirname "$0")"
if [ ! -f .godot/extension_list.cfg ]; then
  mkdir -p .godot
  printf 'res://addons/libram/libram.gdextension\n' > .godot/extension_list.cfg
fi
GODOT_BIN="${GODOT:-godot}"
TESTS=(
  libram_smoke.gd
  libram_types_test.gd
  libram_error_test.gd
  libram_class_runner.gd
  libram_import_runner.gd
  libram_inherit_runner.gd
  libram_godot_import_runner.gd
  libram_godot_node_import_runner.gd
  libram_hot_reload_runner.gd
  libram_ts_runner.gd
  libram_ts_hot_reload_runner.gd
  libram_new_constructor_runner.gd
  libram_dynamic_import_runner.gd
  libram_worker_test.gd
  libram_icu_bridge_runner.gd
  libram_module_graph_test.gd
  libram_enums_test.gd
)

failed=0
for test_name in "${TESTS[@]}"; do
  if "$GODOT_BIN" --headless --path . --script "res://tests/$test_name" >/tmp/libram_test_output 2>&1; then
    echo "PASS $test_name"
  else
    echo "FAIL $test_name"
    tail -40 /tmp/libram_test_output
    failed=1
  fi
done
exit $failed
