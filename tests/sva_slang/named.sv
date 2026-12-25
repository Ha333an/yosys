// named properties and sequences with arguments, defaults, and nested ones
module top (input clk, rst, input [2:0] data);
	reg req = 0, busy = 0, ack = 0;
	reg [2:0] q1 = 0, q2 = 0;
	reg [1:0] seen = 0;
	always @(posedge clk) begin
		req <= data[0] && !busy && !req;
		busy <= req;
		ack <= busy;
		q1 <= data;
		q2 <= q1;
		seen <= seen + (seen != 3);
		if (rst) {req, busy, ack} <= 0;
	end

	sequence s_delay(x, n, y);
		x ##n y;
	endsequence

	property p_ack(r, a, int unsigned n = 2);
		@(posedge clk) disable iff (rst) r |-> ##n a;
	endproperty

	property p_nested(sequence s, property p);
		@(posedge clk) s |-> p;
	endproperty

`ifdef FAIL
	a_ack: assert property (p_ack(req, ack, 1));
`else
	a_ack: assert property (p_ack(.r(req), .a(ack)));
`endif
	a_data: assert property (p_nested(s_delay(seen == 1, 1, seen == 2), q2 == $past(data, 2)));
endmodule
