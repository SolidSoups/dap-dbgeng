# run.sh mode [sleepMs]: target + probe, then 4 s alone; prints the target's verdict
./ce.exe ${2:-2} > t_$1.txt 2>&1 & T=$!
sleep 1; P=$(head -1 t_$1.txt | tr -d '\r' | cut -d' ' -f2)
echo "=== $1"; timeout ${3:-60} ./probe.exe $P $1 2>&1; sleep 4
if kill -0 $T 2>/dev/null; then echo "target: alive"; else wait $T; X=$?; echo "target: EXITED (low byte) $X"; fi
grep -E "CORRUPT|CRASH" t_$1.txt | sort | uniq -c | head -5; tail -2 t_$1.txt; kill -9 $T 2>/dev/null
