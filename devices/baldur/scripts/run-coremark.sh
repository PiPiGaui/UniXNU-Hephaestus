#!/bin/sh
# SPDX-License-Identifier: MIT
# Run upstream CoreMark binaries on Android and macOS. Keep the original lines
# so a comparison can be audited without relying on the summary.
set -eu
export LC_ALL=C
cd "$(dirname "$0")"
for n in 1 8; do
    test -x "./coremark$n" || { echo "Missing executable coremark$n" >&2; exit 2; }
done
if command -v getprop >/dev/null; then
    for p in ro.product.model ro.soc.model ro.build.version.release; do
        echo "$p=$(getprop "$p")"
    done
else
    uname -smr
    sysctl kern.sched hw.ncpu 2>/dev/null || :
fi

run_case() {
    n=$1
    seed=$2
    phase=$3
    expected=0xe9f5
    final=0xa14c
    if [ "$seed" = 0x3415 ]; then
        expected=0x18f2
        final=0x9c0f
    fi
    echo "---- $phase threads=$n seed=$seed ----"
    output=$("./coremark$n" "$seed" "$seed" 0x66 600000 7 1 2000)
    printf '%s\n' "$output"
    # Android shells may not ship awk. Parse the pinned upstream output in sh.
    secs=0 iterations=0 seen=0 valid=0 score= crc=
    while IFS= read -r line; do
        last=${line##* }
        case "$line" in
            'Total time (secs):'*) secs=${last%%.*} ;;
            'Iterations '*:*) iterations=$last ;;
            seedcrc*) crc=$last ;;
            *']crcfinal '*)
                if [ "$last" != "$final" ]; then echo "CRC mismatch" >&2; exit 1; fi
                seen=$((seen + 1)) ;;
            'Correct operation validated.'*) valid=1 ;;
            'CoreMark 1.0 : '*) score=${line#CoreMark 1.0 : }; score=${score%% *} ;;
        esac
    done <<EOF
$output
EOF
    if [ "$valid" != 1 ] || [ "$seen" != "$n" ] || [ "$crc" != "$expected" ] ||
        [ "$iterations" != "$((600000 * n))" ] || [ "$secs" -lt 10 ]; then
        echo "Invalid run, see the raw output above." >&2
        exit 1
    fi
    if [ "$seed" = 0 ]; then
        case "$score" in ''|*[!0-9.]*|*.*.*|.*) echo "Missing or malformed score" >&2; exit 1 ;; esac
        [ "${score%%.*}" -gt 0 ] || exit 1
        if [ "$n" = 1 ]; then one="$one $score"; else eight="$eight $score"; fi
    fi
}
median3() {
    printf '%s\n' "$@" | sort -n | sed -n '2p'
}
one=
eight=
run_case 1 0x3415 validation
run_case 8 0 B
run_case 8 0x3415 validation
run_case 1 0 B
run_case 8 0 C
run_case 1 0 C
run_case 8 0 D
run_case 1 0 D
# Results contain only numeric fields read from the validated CoreMark lines.
echo "CoreMark 1.0 median (iterations/s) 1T=$(median3 $one) 8T=$(median3 $eight)"
