// Properties without a time limit. Each case is a task: OK=1 holds, OK=0 fails
module top (input clk, input go, x);
	parameter int CASE = 0;
	default clocking @(posedge clk); endclocking
	reg [2:0] c = 0;                      // free running
	always @(posedge clk) c <= c + 1;
	reg [1:0] h = 0;                      // stops at 3
	always @(posedge clk) if (h != 3) h <= h + 1;
	reg pend = 0;                         // served if `go`
	always @(posedge clk) pend <= pend ? !go : x;

	if (CASE == 1) assert property (c == 1 |-> s_eventually c == 0);
	if (CASE == 2) assert property (h == 1 |-> s_eventually h == 0);
	if (CASE == 3) assert property (c == 1 |-> strong(##[1:$] c == 3 ##2 c == 5));
	if (CASE == 4) assert property (c == 1 |-> strong(##[1:$] c == 3 ##2 c == 6));
	if (CASE == 5) assert property (h == 0 |-> h < 3 s_until h == 3);
	if (CASE == 6) assert property (h == 3 |-> h == 3 s_until h == 0);
	if (CASE == 7) assert property (h == 3 |-> h == 3 until h == 0);
	if (CASE == 8) assert property (pend |-> s_eventually !pend);
	if (CASE == 9) begin
		assume property (s_eventually go);
		assert property (pend |-> s_eventually !pend);
	end
	if (CASE == 10) assert property (always s_eventually (c == 6 ##1 c == 7 ##1 c == 0));
	if (CASE == 11) assert property (always s_eventually (c == 6 ##1 c == 7 ##1 c == 1));
	if (CASE == 12) assert property (disable iff (h == 3) h == 1 |-> s_eventually c == 0 && h == 0);
	if (CASE == 13) assert property (not strong(c == 1 ##[1:$] c == 1));
	if (CASE == 14) assert property (h == 0 |-> not (h == 0 [*1:$] ##1 h == 2));
	if (CASE == 15) assert property (x |-> s_eventually [2:$] c[0]);
	if (CASE == 16) assert property (@(posedge clk iff go) h == 1 |-> s_eventually h == 3);
	if (CASE == 17) assert property (s_nexttime[2] (s_eventually h == 1));
	if (CASE == 18) assert property ((c == 0 ##[1:$] c == 0) |-> s_eventually c == 4);
	// attempts overlap, and need different times
	if (CASE == 19) assert property (c[0] |-> strong(##[1:$] c == 3 ##1 c == 4 ##1 c == 5));
	if (CASE == 20) assert property (c[0] |-> strong(##[1:$] h == 2 ##1 h == 3 ##1 c == 5));
	if (CASE == 21) assert property (always (c == 2 |-> s_eventually (c == 5 and nexttime c == 6)));
	if (CASE == 22) assert property (always (x |-> s_eventually (go and nexttime go)));
	if (CASE == 23) begin
		assume property (s_eventually go);
		assert property (x |-> strong(go [->3]));
	end
endmodule
