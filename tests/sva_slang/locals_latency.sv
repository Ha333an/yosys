// local variable which is compared after a variable latency
module top (input clk, valid, stall, input [7:0] d);
	reg [7:0] held = 0;
	reg busy = 0, done = 0;
	always @(posedge clk) begin
		done <= 0;
`ifdef FAIL
		if (valid) held <= d; // also if busy
`else
		if (valid && !busy) held <= d;
`endif
		if (valid && !busy) busy <= 1;
		else if (busy && !stall) {busy, done} <= 2'b01;
	end
	sequence s_wrong;
		logic [7:0] x;
		(valid && !busy, x = d) ##1 done [->1] ##0 held != x;
	endsequence
	a_take: assert property (@(posedge clk) not s_wrong);
endmodule
