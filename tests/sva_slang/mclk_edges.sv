// SBY option: multiclock on
// both edges of a clock, event lists, reset between the clock edges
module top (input clk, clk2, rst, a);
	reg p = 0, n = 0; reg [1:0] c = 0;
	always @(posedge clk) p <= a;
	always @(negedge clk) n <= p;
	always @(posedge clk or posedge rst) if (rst) c <= 0; else if (c != 3) c <= c + 1;
`ifdef FAIL
	assert property (@(posedge clk) a |=> @(posedge clk) n ##1 0);
`else
	assert property (@(posedge clk) a |=> @(negedge clk) p ##1 @(posedge clk) n);
	assert property (@(edge clk) 1 |=> $past(clk) != clk);
	assert property (disable iff (rst) @(posedge clk) c == 1 |=> @(negedge clk) c == 2);
	assert property (@(posedge clk or posedge clk2) $rose(a) |-> a);
	assert property (@(posedge clk) not (a ##1 @(negedge clk) !p));
`endif
endmodule
