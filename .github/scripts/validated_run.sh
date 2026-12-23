#!/usr/bin/env bash
# In place of build/nexus_run where validation.sh runs a script that starts several of them: each with a log of its own
# (the layer empties its log when it starts).
d=$(mktemp -d "$VALIDATION_DIR/XXXXXX")
sed "s|^khronos_validation.log_filename = .*|khronos_validation.log_filename = $d/log|" "$VK_LAYER_SETTINGS_PATH" > "$d/vk_layer_settings.txt"
VK_LAYER_SETTINGS_PATH="$d/vk_layer_settings.txt" exec "$(dirname "$0")/../../build/nexus_run" "$@"
