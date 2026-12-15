# One case: its own steps.exe. usage: stepprobe.sh <mode> <kind> <where> <steps> <noise threads> <period> <work>
cd "$(dirname "$0")"
./steps.exe $5 $6 $7 > out_target_$$.txt & T=$!
sleep 0.7; W=$(cat /proc/$T/winpid)
R=$(timeout 100 ./stepprobe.exe $W $1 $2 $3 $4)
sleep 1
if kill -0 $T 2>/dev/null; then X=""; else wait $T; X=" TARGET DEAD, exit $? $(grep -c CORRUPT out_target_$$.txt) corrupt"; fi; echo "$5x$6/$7 $R$X"
kill $T 2>/dev/null
