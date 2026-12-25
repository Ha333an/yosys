module removed_assertions_sub(input clk, input a);
`ifndef SYNTHESIS
	assert property (@(posedge clk) a);
`endif
endmodule
