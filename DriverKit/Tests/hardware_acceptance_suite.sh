#!/bin/bash
set -euo pipefail
export LC_ALL=C

app=/Applications/USBDriverHost.app
host="$app/Contents/MacOS/USBDriverHost"
driver=com.d435avsr.usbhost.driver
extension="$app/Contents/Library/SystemExtensions/$driver.dext"
root=$(cd "$(dirname "$0")/.." && pwd)

fail() { printf 'FAIL %s\n' "$*" >&2; exit 1; }
blocked() {
    printf 'BLOCKED %-16s %s\n        Remedy: %s\n' "$1" "$2" "$3"
    blockers=$((blockers + 1))
}

# Match IDs within one registry entry, then carry its registry ID across planes.
target_ids() {
    ioreg -p IOUSB -w0 -l | awk '
        function emit() { if (id && vendor && product) print id }
        /\+-o .*<class / {
            emit()
            id = ""; vendor = product = 0
            if ($0 ~ /<class IOUSBHostDevice, id / && match($0, /id 0x[0-9a-fA-F]+/))
                id = substr($0, RSTART + 3, RLENGTH - 3)
            if ($0 ~ /<class IORegistryEntry,/) root = 1
        }
        /^[ |]*"idVendor" = (32902|0[xX]8086)$/ { vendor = 1 }
        /^[ |]*"idProduct" = (2874|0[xX]0*[bB]3[aA])$/ { product = 1 }
        END { if (!root) exit 1; emit() }
    '
}

preflight() {
    local blockers=0 result identities ids
    if result=$(csrutil status 2>&1) && grep -Eq '^System Integrity Protection status: disabled\.$' <<<"$result"; then
        printf 'PASS    SIP              %s\n' "$result"
    else
        blocked SIP "$result" 'For ad hoc testing on an isolated test Mac only, run csrutil disable in Recovery and reboot. Restore with csrutil enable in Recovery after testing.'
    fi
    if result=$(systemextensionsctl developer 2>&1) &&
        grep -Eiq '^((system extension )?developer mode( is|:)? )?(on|enabled)\.?$' <<<"$result"; then
        printf 'PASS    Developer mode   %s\n' "$result"
    else
        blocked 'Developer mode' "$result" 'sudo systemextensionsctl developer on'
    fi
    if identities=$(security find-identity -v -p codesigning 2>&1); then
        result=${identities##*$'\n'}
        if [[ $result =~ ^[[:space:]]*[1-9][0-9]*" valid identities found"$ ]]; then
            printf 'PASS    Signing          %s\n' "$result"
        else
            blocked Signing "$result" 'Import your signing certificate and private key with open "/path/to/identity.p12", then run security find-identity -v -p codesigning'
        fi
    else
        blocked Signing "$identities" 'Check keychain access with security find-identity -v -p codesigning'
    fi
    if [[ -x $host && -f $host && -f $app/Contents/Info.plist &&
          -f $extension/$driver && -x $extension/$driver && -f $extension/Info.plist &&
          ! -e $extension/Contents ]]; then
        printf 'PASS    Installation     %s\n' "$app"
    else
        blocked Installation "$app is missing or incomplete" "sudo make -C \"$root\" install"
    fi
    if ! ids=$(target_ids); then
        blocked USB 'IOUSB registry query failed' 'ioreg -p IOUSB -w0 -l'
    elif [[ -z $ids ]]; then
        blocked USB 'No 0x8086:0x0B3A device found' 'Connect the D435i and run ioreg -p IOUSB -w0 -l'
    else
        printf 'PASS    USB              0x8086:0x0B3A registry ID %s\n' "$ids"
    fi
    if (( blockers )); then
        printf 'BLOCKED preflight        %d of 5 prerequisites blocked\n' "$blockers"
    else
        printf 'PASS    preflight        5 of 5 prerequisites passed\n'
    fi
    return 0
}

activation() {
    local listing
    listing=$(systemextensionsctl list) || fail 'systemextensionsctl list failed'
    awk -v driver="$driver" '
        /\[activated enabled\][[:space:]]*$/ {
            for (i = 1; i <= NF; i++) if ($i == driver) { print; found = 1 }
        }
        END { exit !found }
    ' <<<"$listing" || fail "$driver is not [activated enabled]. Run $host --activate and approve the extension."
}

binding() {
    local id
    id=$(target_ids) || return 1
    if [[ -z $id || $id == *$'\n'* ]]; then
        printf 'Expected one D435i, found registry IDs: %s\n' "${id:-none}" >&2
        return 1
    fi
    ioreg -p IOService -w0 -l -r -c IOUSBHostDevice | awk -v id="$id" -v server="$driver" '
        function finish() { if (direct && active && transport && correctServer) drivers++ }
        /\+-o .*<class / {
            finish()
            direct = active = transport = correctServer = 0
            depth = index($0, "+-o")
            if (inside && depth <= base) inside = 0
            if (index($0, "<class IOUSBHostDevice, id " id ",")) {
                inside = 1; base = depth; next
            }
            if (!inside) next
            direct = depth == base + 2
            active = /, active,/
            if (/AppleUSBHostCompositeDevice|AppleUserUSBHostHIDDevice/) conflict = $0
            next
        }
        inside && /^[ |]*"UsbExclusiveOwner" = / && /AppleUSBHostCompositeDevice|AppleUserUSBHostHIDDevice/ {
            conflict = $0
        }
        direct && /^[ |]*"IOUserClass" = "USBTransportDriver"$/ { transport = 1 }
        direct && /^[ |]*"IOUserServerName" = / { correctServer = $NF == "\"" server "\"" }
        END {
            finish()
            if (conflict) print "Conflicting owner on " id ": " conflict > "/dev/stderr"
            if (drivers != 1 || conflict) exit 1
            print id
        }
    '
}

require_user() {
    (( EUID != 0 )) || fail 'Run as the logged-in user without sudo.'
    [[ -x $host && -f $host ]] || fail "Missing executable $host"
}

smoke() {
    watchdog "${1:-15}" smoke "$host" --smoke-test ||
        fail 'Device open, descriptor enumeration or EP0 smoke test failed'
}

pid=
monitor=
cleanup() {
    if [[ -n $monitor ]]; then
        kill "$monitor" 2>/dev/null || true
        wait "$monitor" 2>/dev/null || true
    fi
    if [[ -n $pid ]]; then
        kill -KILL "$pid" 2>/dev/null || true
        wait "$pid" 2>/dev/null || true
    fi
    rm -f "$log" "$log.events" "$log.host" "$log.host.pid"
}

# Require two successive, advancing payload reports after the baseline.
progress() {
    awk -v wake="${2:-$1}" '
        / frames=/ {
            if ($0 !~ / frames=[0-9]+ bytes=[0-9]+ drops=[0-9]+ gaps=0 errors=0$/) bad = 1
            split($3,f,"="); split($4,b,"=")
            advancing = NR > wake && f[2]+0 > frames && b[2]+0 > bytes ? advancing + 1 : 0
            frames = f[2]+0; bytes = b[2]+0
        }
        END { exit bad ? 2 : (advancing < 2) }
    ' "$log"
}

test_progress() {
    local sequence count result
    log=$(mktemp)
    trap cleanup EXIT
    for sequence in '2 2 2' '2 2 3' '2 3 4' '1 2 2 3' '1 2 3 4'; do
        for count in $sequence; do
            printf '1 MiB/s frames=%d bytes=%d drops=0 gaps=0 errors=0\n' "$count" "$((count * 64))"
        done >"$log"
        result=0
        if [[ $sequence == 1* ]]; then
            progress 1 2 || result=$?
        else
            progress 1 || result=$?
        fi
        if [[ $sequence == '2 3 4' || $sequence == '1 2 3 4' ]]; then
            (( result == 0 )) || fail "Rejected $sequence"
        else
            (( result == 1 )) || fail "Unexpected status $result for $sequence"
        fi
    done
}

await_data() {
    local deadline=$((SECONDS + 15))
    while kill -0 "$pid" 2>/dev/null && (( SECONDS < deadline )); do
        if progress "$@"; then
            tail -1 "$log"
            return
        elif (( $? != 1 )); then break
        fi
        sleep 0.2
    done
    cat "$log" >&2
    fail "Stream PID $pid failed to deliver sustained payload"
}

start_stream() {
    : > "$log"
    "$host" --resilience-stream --seconds 300 >>"$log" 2>&1 &
    pid=$!
    await_data 0
}

verify_recovery() {
    local timeout=${1:-15}
    smoke "$timeout"
    watchdog "$timeout" stream "$host" --resilience-stream --seconds 4 >"$log" 2>&1 && progress 0 || {
        cat "$log" >&2
        fail 'Fresh session failed to resume payload delivery'
    }
    tail -1 "$log"
}

watchdog() {
    /usr/bin/python3 - "$@" <<'PY'
import signal
import subprocess
import sys

timeout, operation = sys.argv[1:3]
child = subprocess.Popen(sys.argv[3:])
try:
    status = child.wait(timeout=float(timeout))
except subprocess.TimeoutExpired:
    print(f"{operation} watchdog timed out after {timeout} seconds", file=sys.stderr)
    child.kill()
    try:
        child.wait(timeout=2)
    except subprocess.TimeoutExpired:
        sys.exit(f"Failed to reap {operation} PID {child.pid} after SIGKILL")
    sys.exit(124)
if operation == "EP0":
    if status != -signal.SIGKILL:
        sys.exit(f"Expected SIGKILL during EP0, got status {status}")
elif status:
    sys.exit(f"{operation} failed with status {status}")
PY
}

test_control_kill() {
    local status=0 child
    watchdog 3 EP0 /bin/bash -c 'kill -KILL $$'
    if watchdog 3 EP0 /bin/bash -c 'exit 137' 2>"$log"; then
        fail 'Accepted exit 137 as SIGKILL'
    fi
    watchdog 0.5 EP0 /bin/bash -c 'echo $$; exec /bin/sleep 10' >"$log" 2>&1 || status=$?
    (( status == 124 )) && grep -q 'EP0 watchdog timed out' "$log" ||
        fail 'Watchdog did not report a hung child'
    read -r child < "$log"
    [[ $child =~ ^[0-9]+$ ]] && ! kill -0 "$child" 2>/dev/null ||
        fail 'Watchdog did not reap the hung child'
}

test_hung_recovery() {
    local host="$log.host" operation child result
    cat > "$host" <<'SH'
#!/bin/bash
if [[ $1 == "$hang" ]]; then
    echo $$ > "$0.pid"
    exec /bin/sleep 10
fi
SH
    chmod +x "$host"
    for operation in smoke stream; do
        local hang=--smoke-test
        [[ $operation == smoke ]] || hang=--resilience-stream
        export hang
        if result=$(verify_recovery 0.5 2>&1); then
            fail "Accepted hung $operation"
        fi
        [[ $result == *"$operation watchdog timed out"* ]] || fail "$result"
        read -r child < "$host.pid"
        [[ $child =~ ^[0-9]+$ ]] && ! kill -0 "$child" 2>/dev/null ||
            fail "Watchdog did not reap $operation PID $child"
        rm "$host.pid"
    done
}

kill_during_control() {
    watchdog 25 EP0 "$host" --resilience-stream --kill-during-ep0 --seconds 15 >"$log" 2>&1 &&
        progress 0 || {
        cat "$log" >&2
        fail 'Expected SIGKILL during an outstanding EP0 request after payload delivery'
    }
    await_cleanup 1
    verify_recovery
}

kill_stream() {
    local status=0
    kill -9 "$pid" || fail "Stream PID $pid exited before SIGKILL"
    wait "$pid" 2>/dev/null || status=$?
    pid=
    (( status == 137 )) || fail "Expected SIGKILL, got exit status $status"
    await_cleanup 1
    verify_recovery
}

# Poll past asynchronous teardown, but require all stale services and clients to disappear.
check_resources() {
    local expected=$1 drivers clients processes
    local counts
    counts=$(ioreg -p IOService -l -w0 -k IOUserClass -r -d 1 | awk '
        /^[ |]*"IOUserClass" = "USBTransportDriver"$/ { drivers++ }
        /^[ |]*"IOUserClass" = "USBTransportUserClient"$/ { clients++ }
        END { print drivers+0, clients+0 }
    ') || return 1
    read -r drivers clients <<<"$counts"
    [[ $drivers == "$expected" && $clients == 0 ]] || return 1
    processes=$(ps -axo stat=,comm=) || return 1
    awk '
        /USBDriverHost|com\.d435avsr\.usbhost\.driver|USBTransportDriver/ {
            if ($1 ~ /^Z/) zombie = 1
            if ($0 ~ /com\.d435avsr\.usbhost\.driver|USBTransportDriver/) drivers++
        }
        END { exit (zombie || drivers > 1) }
    ' <<<"$processes"
}

await_cleanup() {
    local deadline=$((SECONDS + 10))
    until check_resources "$1"; do
        (( SECONDS < deadline )) || fail "Expected $1 driver service(s), no stale clients, and no duplicate or zombie processes"
        sleep 1
    done
}

await_event() {
    local deadline=$((SECONDS + 10))
    until [[ $(sed -n "${1}p" "$log.events") == "$2" ]]; do
        kill -0 "$monitor" 2>/dev/null && (( SECONDS < deadline )) || fail "Missing SDK event $1 ($2)"
        sleep 0.2
    done
}

hotplug() {
    local cycle old new ids deadline status
    old=$(binding) || fail 'D435i must be bound before unplug testing'
    "$host" --monitor >"$log.events" &
    monitor=$!
    await_event 1 arrived
    for ((cycle=1; cycle<=20; cycle++)); do
        start_stream
        printf 'Cycle %d/20. Unplug the D435i now. Wait for the reconnect prompt.\n' "$cycle"
        deadline=$((SECONDS + 90))
        while :; do
            ids=$(target_ids) || fail 'USB query failed while waiting for unplug'
            [[ -z $ids ]] && break
            if ! kill -0 "$pid" 2>/dev/null; then
                # The device may have disappeared while ioreg was printing its snapshot.
                ids=$(target_ids) || fail 'USB query failed after stream exit'
                [[ -z $ids ]] && break
                fail 'Stream exited before unplug'
            fi
            (( SECONDS < deadline )) || fail 'Unplug was not observed'
            sleep 0.5
        done
        deadline=$((SECONDS + 10))
        while kill -0 "$pid" 2>/dev/null; do
            (( SECONDS < deadline )) || fail "Stream PID $pid remained alive after unplug"
            sleep 0.2
        done
        status=0
        wait "$pid" || status=$?
        pid=
        (( status == 1 )) || fail "Unexpected stream exit after unplug: $status"
        await_event "$((2 * cycle))" removed
        await_cleanup 0
        printf 'Reconnect the D435i now.\n'
        deadline=$((SECONDS + 90))
        until new=$(binding 2>/dev/null) && [[ $new != "$old" ]]; do
            (( SECONDS < deadline )) || fail 'Fresh D435i binding was not observed'
            sleep 1
        done
        await_event "$((2 * cycle + 1))" arrived
        verify_recovery
        await_cleanup 1
        printf 'PASS cycle %d/20 registry ID %s -> %s\n' "$cycle" "$old" "$new"
        old=$new
    done
}

# On Darwin only the first of these raw clocks advances during system sleep.
sleep_time_ns() {
    /usr/bin/python3 - <<'PY'
import time
print(time.clock_gettime_ns(time.CLOCK_MONOTONIC_RAW) - time.clock_gettime_ns(time.CLOCK_UPTIME_RAW))
PY
}

sleep_resume() {
    local before after baseline
    binding || fail 'D435i must be bound before sleep testing'
    start_stream
    baseline=$(wc -l < "$log")
    before=$(sleep_time_ns)
    printf 'Choose Sleep from the Apple menu, wait several seconds, wake the Mac, then press Return.\n'
    read -r || fail 'Sleep verification interrupted'
    after=$(sleep_time_ns)
    (( after - before >= 1000000000 )) || fail 'Less than one second of system sleep observed'
    await_data "$baseline" "$(wc -l < "$log")"
    binding || fail 'D435i binding lost after wake'
    tail -1 "$log"
    kill_stream
}

[[ $# == 1 ]] || fail 'Expected exactly one mode'
case "$1" in
    --self-test) test_progress; test_control_kill; test_hung_recovery ;;
    --preflight) preflight; exit 0 ;;
    --activation) activation ;;
    --binding) binding || fail 'No exclusive USBTransportDriver binding for 0x8086:0x0B3A' ;;
    --functional) require_user; smoke ;;
    --resilience-kill9|--resilience-hotplug|--resilience-sleep)
        require_user
        log=$(mktemp)
        trap cleanup EXIT
        trap 'exit 130' INT TERM HUP
        case "$1" in
            --resilience-kill9) start_stream; kill_stream; kill_during_control ;;
            --resilience-hotplug) hotplug ;;
            --resilience-sleep) sleep_resume ;;
        esac
        ;;
    *) fail 'Use --preflight, --activation, --binding, --functional, --resilience-kill9, --resilience-hotplug or --resilience-sleep' ;;
esac
printf 'PASS %s\n' "$1"
