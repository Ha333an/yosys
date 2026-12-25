// end point of a sequence
module top (input clk, a, b);
	reg a1 = 0, a2 = 0;
	always @(posedge clk) {a2, a1} <= {a1, a};
	sequence s; @(posedge clk) a ##2 b; endsequence
	ap1: assert property (@(posedge clk) s.triggered |-> a2 && b);
`ifdef FAIL
	ap2: assert property (@(posedge clk) b |-> s.triggered);
`else
	ap2: assert property (@(posedge clk) a2 && b |-> s.triggered);
`endif
endmodule
