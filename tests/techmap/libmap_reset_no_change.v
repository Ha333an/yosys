`ifdef MODEL
module ONE_PORT_RAM(input PORT_A_CLK, PORT_A_CLK_EN, PORT_A_RD_SRST, PORT_A_WR_EN,
`ifdef GATE_RDEN
	input PORT_A_RD_EN,
`endif
	input [2:0] PORT_A_ADDR, input [3:0] PORT_A_WR_DATA, output reg [3:0] PORT_A_RD_DATA);
	reg [3:0] cells [0:7];
`ifdef GATE_RDEN
	wire reset = PORT_A_RD_SRST && PORT_A_RD_EN;
	wire read = PORT_A_RD_EN && !PORT_A_WR_EN;
`else
	wire reset = PORT_A_RD_SRST;
	wire read = !PORT_A_WR_EN;
`endif
	always @(posedge PORT_A_CLK)
		if (PORT_A_CLK_EN) begin
			if (PORT_A_WR_EN)
				cells[PORT_A_ADDR] <= PORT_A_WR_DATA;
			if (reset)
				PORT_A_RD_DATA <= 0;
			else if (read)
				PORT_A_RD_DATA <= cells[PORT_A_ADDR];
		end
endmodule
`else
module top(input clk, input clear, input get, input put, input [2:0] addr, input [3:0] d, output reg [3:0] q = 0);
	reg [3:0] store [0:7];
	always @(posedge clk) begin
		if (put)
			store[addr] <= d;
		if (get) begin
			if (clear)
				q <= 0;
			else begin
				// The read port is transparent
				q <= store[addr];
				if (put && addr == addr)
					q <= d;
			end
		end
	end
endmodule
`endif
