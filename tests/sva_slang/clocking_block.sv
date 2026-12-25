// inputs of clocking blocks are sampled like the signals of the assertion
module top (input clk, rst, a, input [3:0] d);
	reg [3:0] q = 0, cnt = 0;
	reg v = 0;
	always @(posedge clk) begin
		v <= a && !rst;
		q <= d;
		if (a) cnt <= cnt + 1;
	end

	clocking cb @(posedge clk);
		default input #1step;
		input a, rst, d, v, cnt;
		input both = {v, q};
	endclocking

	sequence s_start;
		@(cb) cb.a && !cb.rst;
	endsequence

	a_valid: assert property (s_start |=> cb.v);
	a_both: assert property (@(posedge clk) cb.a && !cb.rst |=> cb.both == {1'b1, $past(cb.d)});
`ifdef FAIL
	// the new value of cnt isn't visible at the edge which changes it
	a_cnt: assert property (@(cb) cb.a |-> cb.cnt == 1);
	a_past: assert property (@(cb) cb.a |=> cb.cnt == $past(cnt));
`else
	a_cnt: assert property (@(cb) cb.a |=> cb.cnt == $past(cb.cnt) + 4'd1);
	a_same: assert property (@(cb) cb.cnt == cnt && cb.d == d);
`endif
endmodule
