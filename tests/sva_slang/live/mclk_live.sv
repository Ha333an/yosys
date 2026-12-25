module top (input clk1, clk2, input go);
	reg req = 0; reg [1:0] s = 0;
	always @(posedge clk1) if (go) req <= 1;
`ifdef FAIL
	always @(posedge clk2) s <= {s[0] && go, req};
`else
	always @(posedge clk2) s <= {s[0], req};
`endif
	a: assert property (@(posedge clk1) req |=> @(posedge clk2) s_eventually s[1]);
endmodule
