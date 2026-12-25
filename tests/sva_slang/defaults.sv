// default clocking and default disable, in a module and a generate block
module top (input clk, rst, a);
	reg [3:0] cnt = 0;
	always @(posedge clk)
		if (rst) cnt <= 0;
		else if (a) cnt <= cnt + 1;

	default clocking cb @(posedge clk); endclocking
	default disable iff (rst);

	a_inc: assert property (a |=> cnt == $past(cnt) + 4'd1);
	if (1) begin : g
`ifdef FAIL
		a_keep: assert property (disable iff (0) !a |=> cnt == $past(cnt));
`else
		a_keep: assert property (!a |=> cnt == $past(cnt));
`endif
	end
endmodule
