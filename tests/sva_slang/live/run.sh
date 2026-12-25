#!/bin/bash
# run.sh yosys engine [case]: check live.sv, prints the cases with an unexpected result
# result for each case; "-" is without liveness, which needs another mode
S=(0 pass fail pass fail pass fail - fail pass pass fail pass - - pass fail fail pass pass fail pass fail pass)
D=${WORK:-$(mktemp -d)}; cp $(dirname $0)/live.sv $D; cd $D; export S Y=$1 E="$2"
one(){ e=$2; n=l$1; printf '[options]\nmode live\nexpect %s\n[engines]\n%s\n[script]\nread_slang --top top -G CASE=%s live.sv\nprep -top top\n[files]\nlive.sv\n' $e "$E" $1 > $n.sby
 timeout 60 sby --yosys $Y -f $n.sby > $n.log 2>&1; r=$?; [ $r = 0 ] && echo "ok $1 $e" || echo "BAD case $1 expected $e rc=$r $(grep -hE 'ERROR|DONE' $n.log | cut -c1-160 | head -2 | tr '\n' ' ')"; }
export -f one; for i in $(seq 1 23); do [ ${S[$i]} = - ] || echo $i ${S[$i]}; done | xargs -P 12 -L1 bash -c 'one $0 $1' | sort -V
