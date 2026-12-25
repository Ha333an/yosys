// local variables of properties and sequences
module top (input clk, valid, input [7:0] d, input stall);
	reg [7:0] q1 = 0, q2 = 0, held = 0;
	reg v1 = 0, v2 = 0, busy = 0, done = 0;
	reg [1:0] n = 0;
	always @(posedge clk) begin
		q1 <= d + 8'd3; v1 <= valid;
		q2 <= q1; v2 <= v1;
		done <= 0;
		if (valid && !busy) begin held <= d; busy <= 1; n <= 0; end
		else if (busy && !stall) begin
			n <= n + 1;
			if (n == 2) begin busy <= 0; done <= 1; end
		end
	end
	default clocking @(posedge clk); endclocking

`ifdef FAIL
	localparam ADD = 4;
`else
	localparam ADD = 3;
`endif
	property p_pipe;
		logic [7:0] x;
		(valid, x = d) |-> ##2 q2 == x + 8'(ADD);
	endproperty
	a_pipe: assert property (p_pipe);

	// variable latency
	sequence s_take(v);
		logic [7:0] x;
		(valid && !busy, x = d) ##1 done [->1] ##0 v != x;
	endsequence
	a_take: assert property (not s_take(held));

	// two variables
	property p_two;
		logic [7:0] x, y;
		(valid, x = d) ##1 (1, y = d) |-> ##1 q2 == x + 8'd3 && q1 == y + 8'd3;
	endproperty
	a_two: assert property (p_two);
endmodule
