// assumptions with sequences restrict the inputs
module top (input clk, req, ack);
	default clocking @(posedge clk); endclocking
	reg [2:0] wait_cnt = 0;
	always @(posedge clk) wait_cnt <= (req && !ack) ? wait_cnt + (wait_cnt != 7) : 0;
	m_hold: assume property (req && !ack |=> req);
`ifndef FAIL
	m_ack: assume property ($rose(req) || (req && $past(ack)) |-> ##[0:3] ack);
	m_start: restrict property (wait_cnt == 0 && req |-> ##[0:3] ack);
`endif
	a_wait: assert property (wait_cnt <= 3);
endmodule
