#!/bin/bash
# run.sh yosys engine [case]: check live.sv, prints the cases with an unexpected result
# result for each case; "-" is without liveness, which needs another mode
S=(0 pass fail pass fail pass fail - fail pass pass fail pass - - pass fail fail pass pass fail pass fail pass)
D=${WORK:-$(mktemp -d)}; cp $(dirname $0)/*live.sv $D; cd $D; export S Y=$1 E="$2"
one(){ e=$2; n=l$1; printf '[options]\nmode live\nexpect %s\n[engines]\n%s\n[script]\nread_slang --top top -G CASE=%s live.sv\nprep -top top\n[files]\nlive.sv\n' $e "$E" $1 > $n.sby
 timeout 60 sby --yosys $Y -f $n.sby > $n.log 2>&1; r=$?; [ $r = 0 ] && echo "ok $1 $e" || echo "BAD case $1 expected $e rc=$r $(grep -hE 'ERROR|DONE' $n.log | cut -c1-160 | head -2 | tr '\n' ' ')"; }
export -f one; for i in $(seq 1 23); do [ ${S[$i]} = - ] || echo $i ${S[$i]}; done | xargs -P 12 -L1 bash -c 'one $0 $1' | sort -V
# two clocks
two(){ d=; [ $1 = fail ] && d='-D FAIL'; printf '[options]\nmode live\nmulticlock on\nexpect %s\n[engines]\n%s\n[script]\nread_slang --top top %s mclk_live.sv\nprep -top top\n[files]\nmclk_live.sv\n' $1 "$E" "$d" > m$1.sby
 timeout 100 sby --yosys $Y -f m$1.sby > m$1.log 2>&1 && echo "ok mclk $1" || echo "BAD mclk $1 $(grep -hE 'ERROR|DONE' m$1.log | cut -c1-160 | head -2 | tr '\n' ' ')"; }
two pass & two fail & wait
R=(0 pass fail fail fail pass fail fail pass fail)
settle(){ e=$2; m=; [ $1 -ge 8 ] && m='multiclock on\n'; printf "[options]\nmode live\n${m}expect $e\n[engines]\n$E\n[script]\nread_slang --top top -G CASE=$1 settle_live.sv\nprep -top top\n[files]\nsettle_live.sv\n" > s$1.sby
 timeout 100 sby --yosys $Y -f s$1.sby > s$1.log 2>&1 && echo "ok settle $1 $e" || echo "BAD settle $1 expected $e $(grep -hE 'ERROR|DONE' s$1.log | cut -c1-160 | head -2 | tr '\n' ' ')"; }
for i in 1 2 3 4 5 6 7 8 9; do settle $i ${R[$i]} & done; wait
