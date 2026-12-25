// loops with strong and weak operators
module top (input clk, clk2, start, noise);
	parameter CASE = 0;
	reg [1:0] n = 0; reg lock = 0, run = 0, t = 0;
	always @(posedge clk) begin
		t <= !t;
		if (start) run <= 1;
		if (run && n != 3) n <= n + 1;
		if (n == 3) lock <= 1;
		if (CASE == 2 && noise) lock <= 0;
	end
	default clocking @(posedge clk); endclocking
	generate
	if (CASE == 1 || CASE == 2) a: assert property (run |-> s_eventually always lock);
	// one of the two is violated, whatever the order
	if (CASE == 3) begin a: assert property (s_eventually always t); b: assert property (run |-> s_eventually always lock); end
	if (CASE == 4) begin b: assert property (run |-> s_eventually always lock); a: assert property (s_eventually always t); end
	if (CASE == 5) a: assert property (s_eventually (t until lock) or always !run);
	if (CASE == 6) a: assert property (s_eventually (t until lock));
	// each match in the loop starts something which never completes
	if (CASE == 7) a: assert property (s_eventually (1 ##[1:$] t |-> strong(##[1:$] start && !start)));
	if (CASE == 8) a: assert property (@(posedge clk) run |=> @(posedge clk2) s_eventually always lock);
	if (CASE == 9) a: assert property (@(posedge clk) run |=> @(posedge clk2) s_eventually always !lock);
	endgenerate
endmodule
