// the end of a sequence has to be found for each match, not only the first one
module top (input clk, a, b);
	reg [2:0] n = 0;
	always @(posedge clk) n <= n + 1;
	sequence s1; @(posedge clk) n == 1 ##[1:$] n[0]; endsequence
	sequence s2; @(posedge clk) n[2] [*1:3]; endsequence
`ifdef FAIL
	assert property (@(posedge clk) s1.triggered |-> n == 3);
`else
	assert property (@(posedge clk) n > 1 && n[0] |-> s1.triggered);
	assert property (@(posedge clk) n[2] |-> s2.triggered);
`endif
endmodule
