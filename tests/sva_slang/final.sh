#!/bin/bash
# final.sh yosys: assertions in final blocks give a warning, and --final-assertions checks them in every cycle
Y=${1:-yosys}; T=$(mktemp -d); trap 'rm -rf $T' EXIT; bad=0
cat > $T/final.sv <<'EOF'
module top (input clk, input [1:0] a, output reg [2:0] count);
	reg [7:0] mem [0:3];
	reg [7:0] sum = 0;
	integer errors = 0;
	initial count = 0;
	initial for (int i = 0; i < 4; i++) mem[i] = 0;
	always @(posedge clk) begin
		if (count < 5) count <= count + 1;
		mem[a] <= mem[a] & 8'h0f;
	end
	final begin
		int limit;
		limit = `LIMIT;
		$display("count %0d", count);
		in_range: assert (count <= limit || $test$plusargs("no_check")) else $error("count %0d", count);
		if (a == 1) begin
			assert (mem[a] < 8'h10);
			errors = errors + 1;
		end
		for (int i = 0; i < 4; i++) assert (mem[i] < 8'h10);
	end
	final if (sum != 0) $fatal(1, "sum");
endmodule
EOF
# check name, expected exit code of the SAT solver, LIMIT
sat() {
	$Y -p "read_slang --top top --final-assertions -D LIMIT=$3 $T/final.sv; prep -top top; memory_map; async2sync; chformal -lower; dffunmap;
		select -assert-count 6 t:\$assert; sat -verify -prove-asserts -seq 1 -set-init-undef -tempinduct -maxsteps 8" > $T/log 2>&1 </dev/null; rc=$?
	[ $rc = $2 ] || { echo "BAD final, $1: rc=$rc"; grep ERROR $T/log; bad=1; }
}
sat pass 0 5
sat fail 1 4
$Y -p "read_slang --top top -D LIMIT=4 $T/final.sv; prep; select -assert-none t:\$check" > $T/log 2>&1 </dev/null || { echo "BAD final, without the option"; bad=1; }
[ "$(grep -c 'assertion in a final block is not checked' $T/log)" = 3 ] || { echo "BAD final, warnings"; bad=1; }
$Y -p "read_slang --top top --ignore-assertions --final-assertions -D LIMIT=4 $T/final.sv; prep; select -assert-none t:\$check" > $T/log 2>&1 </dev/null || { echo "BAD final, ignored"; bad=1; }
! grep -q 'final block' $T/log || { echo "BAD final, warning with --ignore-assertions"; bad=1; }
[ $bad = 0 ] && echo "ok   final"; exit $bad
