#!/usr/bin/env bash
# validation.sh <name> <command...>: runs a command under Khronos' validation layer (with synchronisation validation) and
# says what it found as annotations. Exit status 1 when there was any error of either kind.
set +e -uo pipefail
n=$1; shift
d=$(mktemp -d); log="$d/log"; : > "$log"
cat > "$d/vk_layer_settings.txt" <<S
khronos_validation.debug_action = VK_DBG_LAYER_ACTION_LOG_MSG
khronos_validation.report_flags = error
khronos_validation.log_filename = $log
khronos_validation.enables = VK_VALIDATION_FEATURE_ENABLE_SYNCHRONIZATION_VALIDATION_EXT
khronos_validation.validate_sync = true
khronos_validation.enable_message_limit = true
khronos_validation.duplicate_message_limit = 4
S
VK_INSTANCE_LAYERS=VK_LAYER_KHRONOS_validation VALIDATION_DIR="$d" VK_LAYER_SETTINGS_PATH="$d/vk_layer_settings.txt" timeout 1500 "$@" > "$d/out" 2>&1
s=$?
cat "$d"/*/log >> "$log" 2>/dev/null # (of the processes that validated_run.sh started)
echo "== $n: exit $s, $(tail -1 "$d/out")"
python3 - "$n" "$log" <<'P'
import re, sys
name, text = sys.argv[1], open(sys.argv[2], errors="replace").read()
seen = {}
for m in re.split(r"(?m)^(?=\S+\((?:ERROR|WARN))|^(?=Validation Error)", text):
    k = re.search(r"(VUID|SYNC-HAZARD|UNASSIGNED)[-A-Za-z0-9_]*", m)
    if k and k.group(0) not in seen: seen[k.group(0)] = " ".join(m.split())
if not seen:
    print("::notice title=%s::no validation error (%d bytes in the log)" % (name, len(text)))
    sys.exit(0)
for k, m in seen.items(): print(k, m)
print("::warning title=%s::%s" % (name, ("%d kinds: " % len(seen) + ", ".join(seen))[:3500]))
items = [re.sub(r"\(https?://\S+\)", "", v)[:900] for v in seen.values()]
for i in range(0, min(len(items), 24), 4): print("::warning title=%s %d::%s" % (name, i, "%0A".join(items[i:i + 4])))
sys.exit(1)
P
v=$?
[ $s -eq 0 ] || echo "::warning title=$n::exit $s: $(grep -v '^ok' "$d/out" | tail -5 | tr '\n' ' ' | cut -c1-1500)"
[ $s -eq 0 ] && [ $v -eq 0 ]
