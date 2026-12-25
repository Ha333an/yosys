// SBY option: multiclock on
// two-clock handshake: data is stable until it was taken in the other domain
module top (input clk1, clk2, send, input [3:0] din);
	reg req = 0, ack = 0; reg [3:0] data = 0, out = 0;
	reg r1 = 0, r2 = 0, r3 = 0, a1 = 0, a2 = 0, got = 0;
	wire busy = req != a2;
	always @(posedge clk1) begin
`ifdef FAIL
		if (send) begin req <= !req; data <= din; end // also if busy
`else
		if (send && !busy) begin req <= !req; data <= din; end
`endif
		{a2, a1} <= {a1, r3};
	end
	always @(posedge clk2) begin
		{r3, r2, r1} <= {r2, r1, req};
		got <= r2 != r3;
		if (r2 != r3) out <= data;
	end

	// the request arrives in the second or third cycle of the other clock
	a_arrive: assert property (@(posedge clk1) send && !busy |=> @(posedge clk2) ##[1:2] r2 == req);
	// nothing gets lost or changed on its way
	property p_data;
		logic [3:0] x;
		@(posedge clk1) (send && !busy, x = din) |=> @(posedge clk2) (r2 != r3) [->1] ##1 out == x;
	endproperty
	a_data: assert property (p_data);
	// no new data before the old one was taken
	sequence s_sent; @(posedge clk1) send && !busy; endsequence
	a_once: assert property (@(posedge clk2) s_sent.matched |-> ##[0:3] r2 != r3);
endmodule
