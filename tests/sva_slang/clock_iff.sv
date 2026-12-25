// clock with an enable, negative edge, and sampled values with a gate
module top (input clk, en, a);
	reg a_q = 0, a_q2 = 0, first = 1, n = 0;
	always @(posedge clk) if (en) {a_q2, a_q, first} <= {a_q, a, 1'b0};
	always @(negedge clk) n <= a;
`ifdef FAIL
	a1: assert property (@(posedge clk) a |=> a_q);
`else
	a1: assert property (@(posedge clk iff en) a |=> a_q);
`endif
	a2: assert property (@(posedge clk) !first |-> a_q == $past(a, 1, en));
	a3: assert property (@(posedge clk) !first |-> a_q == $past(a,,, @(posedge clk iff en)));
endmodule
