#!/bin/sh
# Vex test suite. Runs ON the QNX 8.0 target, in the directory holding the
# built binaries (vex, actuator, controller, pumpd, pumpctl).
#
#   sh run_tests.sh [quick|full|soak]   (default full; soak rounds: $VEX_SOAK_ROUNDS, default 100)
#
# Output is TAP. Every crash Vex injects is a real SIGKILL of a real QNX
# process; the suite counts them and prints the total at the end.

MODE=${1:-full}
cd "$(dirname "$0")" || exit 2
export PATH=.:$PATH
OUT=${VEX_TEST_OUT:-/tmp/vex-tests}
rm -rf "$OUT"; mkdir -p "$OUT"

T=0; FAILED=0; CRASHES=0
ok()   { T=$((T+1)); echo "ok $T - $1"; }
nok()  { T=$((T+1)); FAILED=$((FAILED+1)); echo "not ok $T - $1"; [ -n "$2" ] && echo "#   $2"; }
check(){ if [ "$1" = "$2" ]; then ok "$3"; else nok "$3" "expected [$2] got [$1]"; fi; }
cnt()  { _c=$(grep -c -- "$1" "$2" 2>/dev/null); echo ${_c:-0}; }   # count matching lines
runs_of() { cnt '"point"' "$1"; }
addcrash() { _f=$(cnt '"fired":1' "$1"); CRASHES=$((CRASHES+_f)); }

BRAKE="-s ./actuator";   BRAKE_FIX="-s './actuator -d'"
PUMP="-s ./pumpd";       PUMP_FIX="-s './pumpd -d'"

# --------------------------------------------------------------- 1. single runs
section1() {
  for sys in brake pump; do
    if [ $sys = brake ]; then S="./actuator"; C="./controller -n 6"; else S="./pumpd"; C="./pumpctl -n 6"; fi
    vex run -s "$S" -c "$C" -q >/dev/null; check $? 0 "$sys: clean run passes"
    vex run -s "$S" -c "$C" -P C -a 3 -q -j $OUT/r.json >/dev/null; rc=$?; addcrash $OUT/r.json
    check $rc 1 "$sys naive: crash at C (hit 3) is reported as a duplicate"
    check "$(cnt '"duplicates":1' $OUT/r.json)" 1 "$sys naive: exactly one request applied twice"
    check "$(cnt '"client_state":"REPLY-blocked"' $OUT/r.json)" 1 "$sys naive: kernel saw the client REPLY-blocked at C"
    vex run -s "$S -d" -c "$C" -P C -a 3 -q -j $OUT/r.json >/dev/null; rc=$?; addcrash $OUT/r.json
    check $rc 0 "$sys fixed: same crash at C passes"
    vex run -s "$S" -c "$C" -P B -a 3 -q -j $OUT/r.json >/dev/null; rc=$?; addcrash $OUT/r.json
    check $rc 0 "$sys naive: crash at B is safe (nothing applied yet)"
    vex run -s "$S" -c "$C" -P C -a 99 -q >/dev/null; check $? 3 "$sys: a hit that never happens reports NOFIRE (exit 3)"
  done
  vex run -s ./actuator -c "./controller -n 6" -P A -a 2 -q -j $OUT/r.json >/dev/null; rc=$?; addcrash $OUT/r.json
  check $rc 0 "brake: crash at A is safe"
  check "$(cnt '"client_state":"SEND-blocked"' $OUT/r.json)" 1 "brake: kernel saw the client SEND-blocked at A"
}

# ------------------------------------------------- 2. matrix invariants (n)
# naive server: every C run duplicates exactly one request, every A/B run passes
matrix_naive() { # sys server client n
  j=$OUT/m_$1_naive_$4.json
  vex matrix -s "$2" -c "$3" -q -j $j >/dev/null; rc=$?; addcrash $j
  check $rc 1 "$1 naive matrix n=$4: exit 1 (duplicates found)"
  c=$(cnt '"point":"post_effect"' $j); d=$(grep '"point":"post_effect"' $j | grep -c '"duplicates":1')
  check $d $c "$1 naive matrix n=$4: all $c post_effect runs caught a duplicate"
  check "$(grep -v '"point":"post_effect"' $j | grep -c '"duplicates":[1-9]')" 0 "$1 naive matrix n=$4: no duplicates at A or B"
  check "$(cnt '"lost":[1-9]' $j)" 0 "$1 naive matrix n=$4: nothing lost"
  check "$(cnt '"status":"ERROR"' $j)$(cnt '"status":"TIMEOUT"' $j)" 00 "$1 naive matrix n=$4: no errors or timeouts"
  check "$(grep -v '"point":"pre_receive"' $j | grep '"point"' | grep -vc '"client_state":"REPLY-blocked"')" 0 "$1 naive matrix n=$4: client REPLY-blocked at every B/C crash"
  check "$(grep '"point":"pre_receive"' $j | grep -vc '"client_state":"SEND-blocked"')" 0 "$1 naive matrix n=$4: client SEND-blocked at every A crash"
}
matrix_fixed() {
  j=$OUT/m_$1_fixed_$4.json
  vex matrix -s "$2" -c "$3" -q -j $j -J $OUT/m_$1_fixed_$4.xml >/dev/null; rc=$?; addcrash $j
  check $rc 0 "$1 fixed matrix n=$4: exit 0"
  r=$(runs_of $j); p=$(cnt '"status":"PASS"' $j)
  check $p $r "$1 fixed matrix n=$4: all $r runs PASS"
  check "$(grep -c '<testcase' $OUT/m_$1_fixed_$4.xml)" $r "$1 fixed matrix n=$4: JUnit report has $r testcases"
}
section2() {
  for N in $1; do
    matrix_naive brake ./actuator "./controller -n $N" $N
    matrix_fixed brake "./actuator -d" "./controller -n $N" $N
    matrix_naive pump ./pumpd "./pumpctl -n $N" $N
    matrix_fixed pump "./pumpd -d" "./pumpctl -n $N" $N
  done
}

# --------------------------------------------------------------- 3. soak
section3() {
  i=1; bad=0
  while [ $i -le $1 ]; do
    vex matrix -s ./actuator -c "./controller -n 10" -q -j $OUT/s.json >/dev/null; [ $? = 1 ] || bad=$((bad+1)); addcrash $OUT/s.json
    vex matrix -s "./actuator -d" -c "./controller -n 10" -q -j $OUT/s.json >/dev/null; [ $? = 0 ] || bad=$((bad+1)); addcrash $OUT/s.json
    vex matrix -s ./pumpd -c "./pumpctl -n 10" -q -j $OUT/s.json >/dev/null; [ $? = 1 ] || bad=$((bad+1)); addcrash $OUT/s.json
    vex matrix -s "./pumpd -d" -c "./pumpctl -n 10" -q -j $OUT/s.json >/dev/null; [ $? = 0 ] || bad=$((bad+1)); addcrash $OUT/s.json
    i=$((i+1))
  done
  check $bad 0 "soak: $1 rounds of 4 matrices, every verdict stable"
}

# ----------------------------------------------------------- 4. bad input
section4() {
  vex run -s ./actuator -q >/dev/null 2>&1;                    check $? 2 "usage: missing --client is rejected"
  vex run -s ./actuator -c ./controller -P Z -a 1 -q >/dev/null 2>&1; check $? 2 "usage: unknown point is rejected"
  vex run -s ./actuator -c ./controller -P C -a 0 -q >/dev/null 2>&1; check $? 2 "usage: --hit 0 is rejected"
  vex frobnicate >/dev/null 2>&1;                               check $? 2 "usage: unknown command is rejected"
  vex run -s ./no_such_server -c ./controller -q -j $OUT/e.json >/dev/null 2>&1; check $? 2 "error: missing server binary"
  check "$(cnt 'cannot start server' $OUT/e.json)" 1 "error: missing server is explained in the report"
  vex run -s ./actuator -c ./no_such_client -q >/dev/null 2>&1; check $? 2 "error: missing client binary"
  vex run -s "sleep 60" -c ./controller -q -j $OUT/e.json >/dev/null 2>&1; check $? 2 "error: server that never calls vex_ready()"
  check "$(cnt 'vex_ready' $OUT/e.json)" 1 "error: never-ready server is explained"
  vex run -s false -c ./controller -q >/dev/null 2>&1;   check $? 2 "error: server that exits at once"
  vex run -s ./actuator -c false -q >/dev/null 2>&1;     check $? 2 "error: client that fails"
  vex run -s ./actuator -c "sleep 60" -t 1500 -q -j $OUT/e.json >/dev/null 2>&1; check $? 2 "error: hung client hits the timeout"
  check "$(cnt '"status":"TIMEOUT"' $OUT/e.json)" 1 "error: timeout is reported as TIMEOUT"
  vex run -s ./actuator -c "./controller -n 5000" -q >/dev/null 2>&1; check $? 2 "error: client rejecting bad arguments is an error, not a pass"
}

# --------------------------------------------- 4b. interrupted mid-matrix
section4b() {
  vex matrix -s ./actuator -c "./controller -n 50" -q >/dev/null 2>&1 & vp=$!
  sleep 3; kill -TERM $vp; wait $vp; check $? 130 "interrupt: SIGTERM mid-matrix exits 130"
  sleep 1
  check "$(ls /dev/shmem 2>/dev/null | grep -c '^vex\.')" 0 "interrupt: shared memory removed"
  check "$(pidin -F "%N" 2>/dev/null | grep -cE '(^|/)(actuator|controller) *$')" 0 "interrupt: server and client stopped"
}

# ------------------------------------------- 5. production mode (no runner)
section5() {
  unset VEX_SHM
  ./actuator & sp=$!; sleep 1
  ./controller -n 50; check $? 0 "production: brake works with probes compiled in and no runner"
  kill $sp 2>/dev/null; wait $sp 2>/dev/null
  ./pumpd & sp=$!; sleep 1
  ./pumpctl -n 50; check $? 0 "production: pump works with probes compiled in and no runner"
  kill $sp 2>/dev/null; wait $sp 2>/dev/null
}

# ---------------------------------------------------------- 6. hygiene
section6() {
  sleep 1
  left=$(pidin -F "%N" 2>/dev/null | grep -cE '(^|/)(actuator|controller|pumpd|pumpctl) *$')
  check $left 0 "hygiene: no test processes left running"
  check "$(ls /dev/shmem 2>/dev/null | grep -c '^vex\.')" 0 "hygiene: no Vex shared memory left behind"
}

echo "TAP version 13"
echo "# vex test suite ($MODE) on $(uname -a)"
START=$(date +%s)
if [ "$MODE" = soak ]; then
  section3 ${VEX_SOAK_ROUNDS:-100}
  section6
else
  section1
  if [ "$MODE" = quick ]; then section2 "8"; section3 2; else section2 "6 20 50"; section3 10; fi
  section4
  section4b
  section5
  section6
fi
END=$(date +%s)
echo "1..$T"
echo "# tests: $T   failed: $FAILED   crashes injected: $CRASHES   time: $((END-START)) s"
[ $FAILED = 0 ]
