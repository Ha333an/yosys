#!/bin/bash
# errors.sh yosys: unsupported or wrong properties have to be rejected
Y=${1:-yosys}; T=$(mktemp -d); trap 'rm -rf $T' EXIT; n=0; bad=0
while IFS='|' read -r expect code; do
	[ -z "$code" ] && continue
	n=$((n + 1))
	printf 'module top (input clk, clk2, a, b, c, input [3:0] d);\n%s\nendmodule\n' "$(echo "$code" | tr '@@' '@@')" > $T/$n.sv
	out=$(timeout 60 $Y -p "read_slang --top top $T/$n.sv" </dev/null 2>&1); rc=$?
	if [ $rc = 0 ] || ! echo "$out" | grep -qE "ERROR: .*($expect)"; then
		echo "BAD rc=$rc: $code"; echo "$out" | grep ERROR | head -3; bad=1
	fi
done <<'LIST'
different clocks|p: assert property ((@(posedge clk) a) and (@(posedge clk2) b));
##0 and ##1|p: assert property (@(posedge clk) a ##2 @(posedge clk2) b);
.|p: assert property (@(posedge clk) (a ##1 @(posedge clk2) b) intersect c);
.|p: assert property (@(posedge clk) (a ##1 @(posedge clk2) b) [*2]);
with other operators|sequence s; @(posedge clk2) a ##1 b; endsequence p: assert property (@(posedge clk) s.matched == c);
one clock|always @(posedge clk) p: assert property (@(posedge clk2) a |=> b);
single clock edge|p: assert property (a |=> b);
single clock edge|always @* p: assert property (a |=> b);
single clock edge|initial p: assert property (a |=> b);
recursive|property r(x); x and (1 |=> r(x)); endproperty p: assert property (@(posedge clk) r(a));
local variable|property q; logic [3:0] x; (a, x = d) |=> d == x; endproperty p: assume property (@(posedge clk) q);
local variable|property q; logic [3:0] x; (a, x = d) ##1 d == x; endproperty p: assert property (@(posedge clk) q);
local variable|property q; logic [3:0] x; (a, x = d) [*2] |=> d == x; endproperty p: assert property (@(posedge clk) q);
local variable|property q; logic [3:0] x; (a, x = d) ##1 (b, x = d) |=> d == x; endproperty p: assert property (@(posedge clk) q);
local variable|property q; logic [3:0] x; ((a, x = d) or (b, x = d)) |=> d == x; endproperty p: assert property (@(posedge clk) q);
local variable|property q; logic [3:0] x = d; a |=> d == x; endproperty p: assert property (@(posedge clk) q);
local variable|property q; logic [3:0] x; a |=> d == x; endproperty p: assert property (@(posedge clk) q);
local variable|property q; logic [3:0] x; ((a, x = d) |=> d == x) and d == x; endproperty p: assert property (@(posedge clk) q);
assignment|property q; logic [3:0] x; (a, x += d) |=> d == x; endproperty p: assert property (@(posedge clk) q);
call|p: assert property (@(posedge clk) (a, $display("x")) |=> b);
[Dd]isable|property q; disable iff (c) a; endproperty p: assert property (@(posedge clk) b |-> q);
empty|p: assert property (@(posedge clk) a [*0]);
too|p: assert property (@(posedge clk) first_match((a [*1:300]) ##1 (b [*1:300]) ##1 (c [*1:300])) |=> b);
of a clocking block|clocking k @(posedge clk); input a, b, d; endclocking p: assert property (@(posedge clk2) k.a);
of a clocking block|clocking k @(posedge clk); input a, b, d; endclocking p: assert property (@(negedge clk) k.a);
of a clocking block|clocking k @(posedge clk); input a, b, d; endclocking p: assert property (@(k) disable iff (k.b) k.a);
of a clocking block|clocking k @(posedge clk); input a, b, d; endclocking p: assert property (@(posedge clk iff k.b) k.a);
of a clocking block|clocking k @(posedge clk); input a, b, d; endclocking p: assert property (@(k) $past(k.a, 1, 1, @(posedge clk2)));
of a clocking block|clocking k @(posedge clk); input a, b, d; endclocking wire z = k.a; p: assert property (@(k) z);
of a clocking block|clocking k @(posedge clk); input a, b, d; endclocking always @(posedge clk) p: assert property (k.a);
of a clocking block|clocking k @(posedge clk); input #0 a; endclocking p: assert property (@(k) k.a);
of a clocking block|clocking k @(posedge clk); default input #2; input a; endclocking p: assert property (@(k) k.a);
of a clocking block|clocking k @(posedge clk); input negedge a; endclocking p: assert property (@(k) k.a);
LIST
# Without `multiclock on` the clocks aren't modeled, and the result would be wrong
printf 'module top (input clk, clk2, a, b); p: assert property (@(posedge clk) a |=> @(posedge clk2) b); endmodule\n' > $T/m.sv
out=$($Y -p "read_slang --top top $T/m.sv; prep; async2sync; formalff -clk2ff" </dev/null 2>&1) || true
echo "$out" | grep -q 'ERROR: .*multiclock on' || { echo "BAD: property with two clocks without clk2fflogic"; bad=1; }
echo "$n cases"; exit $bad
