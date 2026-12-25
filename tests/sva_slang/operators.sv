// one check for each operator, on a counter with a known behaviour
module top (input clk);
	reg [3:0] c = 0;
	always @(posedge clk) c <= c + 1;
	default clocking @(posedge clk); endclocking
	wire low = c < 8;
`ifdef FAIL
	localparam int X = 1;
`else
	localparam int X = 0;
`endif
	a01: assert property (c == 1 |-> low [*7] ##1 !low);
	a02: assert property (c == 1 |-> (c[0] [->3]) ##0 c == 5);
	a03: assert property (c == 1 |-> (c[0] [=3]) ##1 c == 7);
	a04: assert property (c == 0 |-> low throughout (##5 c == 5));
	a05: assert property (c == 0 |-> (c == 2 ##1 c == 3) within (c == 0 ##6 1));
	a06: assert property (c == 0 |-> (c[0] [->2]) intersect (##[1:5] c == 3));
	a07: assert property (c == 0 |-> low until c == 8);
	a08: assert property (c == 0 |-> low until_with c == 7 + X);
	a09: assert property (c == 0 |-> nexttime[3] c == 3);
	a10: assert property (c == 0 |-> always [2:5] low);
	a11: assert property (c == 0 |-> s_eventually [2:5] c == 4);
	a12: assert property (not (c == 3 ##1 c != 4));
	a13: assert property (if (c == 4) ##1 c == 5 else 1);
	a14: assert property ((c == 0 #=# c == 1) or c != 0);
	a15: assert property (first_match(low ##[1:$] c == 9) |-> !low);
	a16: assert property (accept_on (c == 3) c != 2 or ##5 0);
	a17: assert property (case (c) 0, 1: ##2 c <= 3; 15: ##1 c == 0; default: c > 1; endcase);
	a18: assert property ((c == 1 ##1 1) or (c == 1 ##2 1) |-> c inside {2, 3});
	a19: assert property ((c == 1 ##1 1) and (c == 1 ##2 1) |-> c == 3);
	a20: assert property ((c == 5) iff (c[2] && c[0] && !c[1] && low));
	a21: assert property (c == 0 implies nexttime c == 1);
endmodule
