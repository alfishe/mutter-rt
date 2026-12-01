#!/bin/sh
# shell_ui_test.py repeated, for flakes and A/B: N runs of each variant,
# interleaved (base, variant, base, ...) so the host's load hits both alike;
# a line per run with its FAIL lines; each run's log and cadence timelines
# (CADENCE_DUMP) and process logs in OUT/NAMEi.log and OUT/NAMEi.dump/.
#
# A variant is NAME or NAME:VAR=VALUE[,VAR=VALUE...], its variables set for
# the test (run.sh passes CADENCE_*, UI_WRAP, MUTTER_* ... into the
# container). The UI process alone: UI_WRAP=env VAR=VALUE.
#
# usage: tools/verification/shell-ui/repeat.sh N [--rate HZ] [--no-gpu] [VARIANT...]
#        (default variant: base)
# e.g.   repeat.sh 3 --rate 144 default "serial:UI_WRAP=env MUTTER_RT_UI_PIPELINE=0"
# env:   OUT (scratch/shell-ui-repeat), BUILD (build-ct)
set -u
cd "$(dirname "$0")/../../.."
n=${1:?usage: $0 N [--rate HZ] [--no-gpu] [VARIANT...]}
shift
rate=""
gpu=--gpu
while [ $# -gt 0 ]; do
  case $1 in
    --rate) rate="--rate $2"; shift 2 ;;
    --no-gpu) gpu=""; shift ;;
    *) break ;;
  esac
done
[ $# -gt 0 ] || set -- base
G=${OUT:-scratch/shell-ui-repeat}
B=${BUILD:-build-ct}
mkdir -p "$G"
RT=tools/verification/rt-test/run.sh
SUI=tools/verification/shell-ui/shell_ui_test.py
i=1
while [ "$i" -le "$n" ]; do
  for v in "$@"; do
    name=${v%%:*}
    vars=""
    case $v in *:*) vars=${v#*:} ;; esac
    load=$(cut -d' ' -f1 /proc/loadavg)
    # VAR=VALUE pairs for env(1), one argument each (values may have spaces)
    (
      IFS=,
      # shellcheck disable=SC2086
      set -- $vars
      # the default splitting back: with IFS=, "--rate 144" stayed one
      # argument, and the test ran at its default 60 Hz
      unset IFS
      timeout 1500 env "$@" CADENCE_DUMP=1 $RT $gpu --ui-libs python3 $SUI $B/src/mutter $rate
    ) > "$G/$name$i.log" 2>&1
    rm -rf "$G/$name$i.dump" && mkdir -p "$G/$name$i.dump"
    # the timelines and the processes' logs (core.log: frames presented by
    # the deferred timeout, MUTTER_DEBUG=render)
    cp $B/shell-ui-test/cadence-*.json $B/shell-ui-test/*.log "$G/$name$i.dump/" 2>/dev/null
    # the core's refresh as shown (the smallest interval between frames it
    # showed): a run at another rate than asked shows here
    grid=$(python3 -c '
import json, sys
iv = []
for f in sys.argv[1:]:
    s = sorted(set(x[0] for x in json.load(open(f))["shown"]))
    iv += [b - a for a, b in zip(s, s[1:]) if b > a]
print("%.1f ms" % (min(iv) / 1e3) if iv else "?")' "$G/$name$i.dump"/cadence-*.json 2>/dev/null)
    echo "$name $i load $load refresh ${grid:-?}: $(grep -aE '^FAIL' "$G/$name$i.log" | cut -c7-110 | tr '\n' ';') $(tail -1 "$G/$name$i.log")"
  done
  i=$((i + 1))
done
echo "logs: $G"
