#!/bin/bash
# The initial value of a register is not used any more if it is cut: all the
# engines have to find the violation in the first step
Y=$1; T=$(mktemp -d); trap 'rm -rf $T' EXIT; cd $T
printf 'module top(input clk); reg [3:0] n = 0; reg first = 1; always @(posedge clk) begin n <= n + 1; first <= 0; end\nalways @* if (first) assert (n == 0); endmodule\n' > c.sv
for e in "smtbmc yices" "abc pdr"; do
	printf "[options]\nmode prove\nexpect fail\n[engines]\n$e\n[script]\nread_verilog -formal -sv c.sv\nprep -top top\ncutpoint top/n\n[files]\nc.sv\n" > c.sby
	timeout 60 sby --yosys $Y -f c.sby > c.log 2>&1 && echo "ok   cutpoint $e" || echo "FAIL cutpoint $e"
done
