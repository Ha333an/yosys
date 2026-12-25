// attributes and functions of Yosys, and <= in initial blocks
module top (input clk);
	(* anyconst *) reg [3:0] k; (* anyseq *) reg [3:0] s; (* gclk *) reg g;
	reg [3:0] last, n, m; reg first = 1; initial n <= 3;
	always @(posedge clk) begin last <= k; first <= 0; n <= n; end
	default clocking @(posedge clk); endclocking
	m_start: assume property ($initstate |-> k > 2);
	a_const: assert property (##1 last == k && k > 2);
	a_init: assert property (n == 3);
	a_first: assert property ($initstate == first);
	always @(posedge g) a_inside: assert ((s inside {k, last}) == (s == k || s == last));
`ifdef FAIL
	a_seq: assert property (##1 $stable(s));
`endif
endmodule
