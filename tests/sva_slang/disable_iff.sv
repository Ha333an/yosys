// a pending attempt is ended by the disable condition
module top (input clk, rst, a);
	reg [2:0] sh = 0;
	always @(posedge clk) sh <= rst ? 0 : {sh[1:0], a};
`ifdef FAIL
	a1: assert property (@(posedge clk) a && !rst |-> ##3 sh[2]);
`else
	a1: assert property (@(posedge clk) disable iff (rst) a |-> ##3 sh[2]);
`endif
endmodule
