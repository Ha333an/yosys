#!/bin/bash
# run.sh [yosys]: SVA tests of read_slang. Each design has to pass, and to fail
# with FAIL defined. Needs sby and yices, and suprove for the liveness tests.
Y=$(realpath "$(command -v "${1:-yosys}")"); cd "$(dirname "$0")"; T=$(mktemp -d); trap 'rm -rf $T' EXIT
cp *.sv $T; export Y T
one() {
	cd $T; def=; [ $2 = fail ] && def='-D FAIL'
	depth=12; multi=; grep -q 'multiclock on' $1.sv && { depth=22; multi='multiclock on\n'; }
	printf "[options]\nmode bmc\ndepth $depth\n$multi"'expect %s\n[engines]\nsmtbmc yices\n[script]\nread_slang --top top %s %s.sv\nprep -top top\n[files]\n%s.sv\n' $2 "$def" $1 $1 > $1_$2.sby
	timeout 200 sby --yosys $Y -f $1_$2.sby > $1_$2.log 2>&1 && echo "ok   $1 $2" || { echo "FAIL $1 $2"; grep -E 'ERROR|failed' $1_$2.log | head -3; }
}
export -f one
{ for f in *.sv; do echo "${f%.sv} pass"; echo "${f%.sv} fail"; done | xargs -P 8 -L1 bash -c 'one $0 $1'
  ./errors.sh $Y && echo "ok   errors"
  ./cutpoint_init.sh $Y
  ./final.sh $Y
  if command -v suprove > /dev/null; then live/run.sh $Y "aiger suprove"; else echo "liveness tests skipped, suprove is missing"; fi
} | tee $T/result
! grep -qE '^(FAIL|BAD)' $T/result
