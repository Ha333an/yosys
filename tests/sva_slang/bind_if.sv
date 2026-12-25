// checker module which is bound to a design, with an interface and a package
package pkg;
	localparam int LATENCY = 2;
	typedef enum logic [1:0] {IDLE, RUN, DONE} state_t;
endpackage
interface bus_if (input clk);
	logic valid, ready;
endinterface
module dut import pkg::*; (input clk, bus_if bus, output state_t state);
	reg [1:0] pipe = 0;
	initial state = IDLE;
	always @(posedge clk) begin
		pipe <= {pipe[0], bus.valid && bus.ready};
		state <= pipe[0] ? DONE : (bus.valid && bus.ready) ? RUN : IDLE;
	end
endmodule
module checks import pkg::*; (input clk, valid, ready, state_t state);
	sequence handshake; valid && ready; endsequence
`ifdef FAIL
	a_done: assert property (@(posedge clk) handshake |-> ##(LATENCY + 1) state == DONE);
`else
	a_done: assert property (@(posedge clk) handshake |-> ##LATENCY state == DONE);
`endif
endmodule
bind dut checks c (.clk, .valid(bus.valid), .ready(bus.ready), .state);
module top (input clk, v, r, output pkg::state_t state);
	bus_if bus(clk);
	assign bus.valid = v, bus.ready = r;
	dut dut(.clk, .bus, .state);
endmodule
