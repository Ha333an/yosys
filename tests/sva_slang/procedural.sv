// assertions inside of procedural blocks: an attempt only starts if the statement is reached
module top (input clk, a, b);
	reg [2:0] cnt = 0;
	reg a_q = 0, a_q2 = 0;
	always @(posedge clk) begin
		cnt <= cnt + 1;
		{a_q2, a_q} <= {a_q, a};
		if (cnt[0]) begin
			a1: assert property (a |=> a_q);
			a2: assert property (@(posedge clk) a |-> ##2 a_q2);
			a3: assert property (##1 !cnt[0]);
		end else begin
`ifdef FAIL
			a4: assert property (##1 !cnt[0]);
`else
			a4: assert property (##1 cnt[0]);
`endif
		end
	end
endmodule
