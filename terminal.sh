#!/usr/bin/env bash
# Run the QoS measurement pipeline and terminal viewer.
set -eo pipefail
cd "$(dirname "$0")"
umask 077
usage() {
    echo 'bash terminal.sh [server_ipv4 [cap_Mbps [loss_pct [P95_ms]]]]'
    echo 'bash terminal.sh --snapshot|--replay [events.jsonl]'
    echo 'bash terminal.sh --follow events.jsonl'
    echo 'Defaults: 127.0.0.1 2 1 40. QOS_PAUSE=1 waits between profiles.'
}
play=
case ${1:-} in
    --help|-h) usage; exit 0 ;;
    --replay|--snapshot|--follow)
        play=$1
        if [[ $# -gt 2 || ($play == --follow && $# != 2) ]]; then
            usage >&2; exit 2
        fi ;;
    *)
        ip=${1:-127.0.0.1}
        cap=${2:-2}
        loss=${3:-1}
        rtt=${4:-40}
        if [[ $# -gt 4 ]] || ! LC_ALL=C awk -v ip="$ip" -v cap="$cap" -v loss="$loss" -v rtt="$rtt" '
            function num(x) { return x ~ /^[0-9]+([.][0-9]+)?$/ }
            BEGIN {
                if (split(ip, a, /[.]/) != 4) exit 1
                for (i=1; i<=4; i++) if (a[i] !~ /^(0|[1-9][0-9]?[0-9]?)$/ || a[i]+0>255) exit 1
                if (!num(cap) || cap+0<=0 || cap+0>10000 || !num(loss) || loss+0>100 || !num(rtt) || rtt+0>500) exit 1
            }'; then
            usage >&2; exit 2
        fi ;;
esac

if [[ ! -f src/iperf_config.h || ! -f Makefile ]]; then
    ./configure --disable-shared --enable-static --without-openssl >/dev/null
fi
if [[ -n $play ]]; then
    if [[ ! -f src/.libs/libiperf.a ]]; then make -s -j2 >/dev/null; fi
    make -s -C qos-auto qos-term
    exec ./qos-auto/qos-term "$play" "${2:-verified/terminal.jsonl}"
fi
make -s -j2 >/dev/null
make -s -C qos-auto qos qos-term
mkdir -p results
r=$(mktemp -d "results/term.XXXXXXXX")
export QOS_EVENTS="$r/events.jsonl" QOS_RTT_LIMIT="$rtt"
: > "$QOS_EVENTS"
pids=()
cleanup() {
    for pid in "${pids[@]}"; do kill "$pid" 2>/dev/null || true; done
    wait || true
    printf '\nResults: %s\n' "$r"
}
trap cleanup EXIT
trap 'exit 130' INT TERM
start() {
    "$@" >>"$r/server.log" 2>&1 &
    local pid=$!
    pids+=("$pid")
    sleep .35
    if ! kill -0 "$pid" 2>/dev/null; then
        cat "$r/server.log" >&2
        exit 1
    fi
}
if [[ $ip == 127.0.0.1 ]]; then
    start ./src/iperf3 -s -B "$ip"
    start ./qos-auto/qos echo "$ip" "$ip"
fi
export QOS_TERMINAL=1
./qos-auto/qos-term --follow "$QOS_EVENTS" &
viewer=$!
pids+=("$viewer")
failed() {
    echo '{"type":"error"}' >> "$QOS_EVENTS"
    wait "$viewer" || true
    tail -n 8 "$r/measure.log" >&2
    exit 1
}
measure() {
    ./qos-auto/qos "$@" >>"$r/measure.log" 2>&1 || failed
}
./src/iperf3 -c "$ip" -u --search --max-loss "$loss" --max-bitrate "${cap}M" \
    -t 5 -J >"$r/search.json" 2>>"$r/measure.log" || failed
measure plan "$r/search.json" --rtt-p95 "$rtt" --out "$r/plan.json"
measure profile "$r/plan.json" "$r/before.json"
if [[ ${QOS_PAUSE:-0} == 1 ]]; then
    echo '{"type":"pause"}' >> "$QOS_EVENTS"
    read -r -p 'Before 완료. 환경을 변경한 후 Enter를 누르세요. ' || failed
fi
measure profile "$r/plan.json" "$r/after.json"
measure compare "$r/before.json" "$r/after.json"
if ! grep -q 'No comparable RTT stages' "$r/measure.log"; then
    measure plot "$r/before.json" "$r/after.json" --out "$r/rtt.svg"
fi
echo '{"type":"done"}' >> "$QOS_EVENTS"
wait "$viewer"
