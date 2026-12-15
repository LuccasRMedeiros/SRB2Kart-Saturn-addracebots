#!/bin/bash
# Repeatable benchmark: plays a replay with -timedemo and reports the game's fps.
#
# usage: tools/bench.sh [options] [replay]
#   replay        .lmp path, absolute or relative to ~/.srb2kart
#                 (default: replay/kart/MAP01-sonic-time-best.lmp)
#   -n N          number of runs (default 3)
#   -o DIR        output dir for logs/profiles (default ~/kart-profiles)
#   -b BIN        game binary (default build/bin/Linux64/Release/lsdl2srb2kart)
#   --nodraw      skip rendering (measures game logic only)
#   --perf        record a perf profile of each run (adds overhead; fps is lower)
#   -t SECS       abort a run after SECS seconds (default 240)
#
# Notes:
#   * The game does not quit after a timedemo; this script stops it once the
#     "avg fps" result line appears.
#   * Keep OUT on a large disk: perf with dwarf call graphs grows quickly.

set -u

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
HOMEDIR="${SRB2WADDIR:-$HOME/.srb2kart}"
RUNS=3
OUT="$HOME/kart-profiles"
BIN="$ROOT/build/bin/Linux64/Release/lsdl2srb2kart"
TIMEOUT=240
NODRAW=0
PERF=0
DEMO="replay/kart/MAP01-sonic-time-best.lmp"

while [ $# -gt 0 ]; do
	case "$1" in
		-n) RUNS=$2; shift 2 ;;
		-o) OUT=$2; shift 2 ;;
		-b) BIN=$2; shift 2 ;;
		-t) TIMEOUT=$2; shift 2 ;;
		--nodraw) NODRAW=1; shift ;;
		--perf) PERF=1; shift ;;
		-h|--help) sed -n '2,19p' "$0" | sed 's/^# \{0,1\}//'; exit 0 ;;
		-*) echo "unknown option: $1" >&2; exit 2 ;;
		*) DEMO=$1; shift ;;
	esac
done

# playdemo always prepends the game's home dir, so it needs a relative path.
case "$DEMO" in
	"$HOMEDIR"/*) DEMO="${DEMO#"$HOMEDIR"/}" ;;
	/*) echo "replay must be inside $HOMEDIR (playdemo only takes paths relative to it): $DEMO" >&2; exit 2 ;;
esac
[ -f "$HOMEDIR/$DEMO" ] || { echo "replay not found: $HOMEDIR/$DEMO" >&2; exit 2; }
[ -x "$BIN" ] || { echo "game binary not found: $BIN (build with: cmake -S . -B build && cmake --build build)" >&2; exit 2; }
if [ $PERF = 1 ] && ! command -v perf >/dev/null; then echo "perf not installed" >&2; exit 2; fi

mkdir -p "$OUT"
export LC_ALL=C
TAG="$(basename "$DEMO" .lmp)$([ $NODRAW = 1 ] && echo -nodraw)"
EXTRA=()
[ $NODRAW = 1 ] && EXTRA+=(-nodraw)

echo "binary: $BIN ($(git -C "$ROOT" rev-parse --short HEAD 2>/dev/null)$(git -C "$ROOT" diff --quiet 2>/dev/null || echo '+dirty'))"
echo "replay: $DEMO  mode: $([ $NODRAW = 1 ] && echo logic-only || echo full-render)  runs: $RUNS  perf: $PERF"

FPS_LIST=()
for r in $(seq "$RUNS"); do
	LOG="$OUT/$TAG.$r.log"
	CMD=("$BIN" -timedemo "$DEMO" "${EXTRA[@]}")
	if [ $PERF = 1 ]; then
		rm -f "$OUT/$TAG.$r.perf"
		CMD=(perf record -F 250 -g --call-graph dwarf,8192 -o "$OUT/$TAG.$r.perf" -- "${CMD[@]}")
	fi
	(cd "$ROOT" && exec "${CMD[@]}") > "$LOG" 2>&1 &
	PID=$!

	REASON=timeout
	for _ in $(seq "$TIMEOUT"); do
		grep -q 'avg fps' "$LOG" && { REASON=ok; break; }
		grep -q 'Failed to read\|cannot be played\|not a SRB2Kart replay\|I_Error' "$LOG" && { REASON=load-error; break; }
		kill -0 $PID 2>/dev/null || { REASON=exited; break; }
		sleep 1
	done
	sleep 1
	pkill -INT -x "$(basename "$BIN")"
	wait $PID 2>/dev/null

	if [ $REASON != ok ]; then
		echo "run $r: FAILED ($REASON), see $LOG" >&2
		grep -E 'ERROR|Failed|I_Error' "$LOG" | head -3 >&2
		continue
	fi
	RES=$(grep 'avg fps' "$LOG" | tail -1)
	SECS=$(echo "$RES" | awk '{print $1}')
	FPS=$(echo "$RES" | awk '{print $3}')
	TICS=$(grep -o 'timed [0-9]* gametics' "$LOG" | tail -1 | awk '{print $2}')
	TPS=$(awk -v t="$TICS" -v s="$SECS" 'BEGIN { printf "%.2f", t/s }')
	LOAD=$(grep -o 'Loaded level in [0-9.]* sec' "$LOG" | awk '{print $4}')
	# -nodraw draws no frames, so measure it in game tics per second instead
	if [ $NODRAW = 1 ]; then FPS_LIST+=("$TPS"); else FPS_LIST+=("$FPS"); fi
	printf 'run %d: %8.2f fps  %9.2f tics/s  %7.3f s  (level load %s s)%s\n' "$r" "$FPS" "$TPS" "$SECS" "${LOAD:-?}" \
		"$([ $PERF = 1 ] && echo "  profile: $OUT/$TAG.$r.perf")"
done

if [ ${#FPS_LIST[@]} -gt 0 ]; then
	UNIT=$([ $NODRAW = 1 ] && echo "tics/s" || echo "fps")
	printf '%s\n' "${FPS_LIST[@]}" | sort -n | awk -v u="$UNIT" '
		{ v[NR]=$1; s+=$1 }
		END { med = (NR%2) ? v[(NR+1)/2] : (v[NR/2]+v[NR/2+1])/2;
		      printf "summary: median %.2f %s, mean %.2f, min %.2f, max %.2f (%d runs)\n", med, u, s/NR, v[1], v[NR], NR }'
else
	exit 1
fi
