#!/usr/bin/env bash
# The members of an interface port have a dot in their name. The generated testbench has to fit to the
# netlist and to show the failure.
set -ex
t=smtbmc_tb_port_names
${YOSYS} -q -p "read_verilog -sv -formal $t.sv; prep -top top; async2sync; formalff -clk2ff; write_smt2 -wires $t.smt2" \
	-p "design -reset; read_verilog -sv $t.sv; prep -top top; write_verilog ${t}_syn.v"
${YOSYS}-smtbmc -s ${SMT_SOLVER:-z3} -t 6 --dump-vlogtb ${t}_tb.v $t.smt2 > $t.log || true
grep "Assert failed in top" $t.log
sed 's/^endmodule/  always @(posedge UUT.q) $display("REPRODUCED");\n&/' ${t}_tb.v > ${t}_tb2.v
iverilog -g2012 -o $t.vvp ${t}_tb2.v ${t}_syn.v
vvp -N $t.vvp | grep REPRODUCED
rm -f $t.smt2 $t.log $t.vvp ${t}_syn.v ${t}_tb.v ${t}_tb2.v
