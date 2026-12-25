module top(input clk, rst, rst2, d, output reg [3:0] n);
	reg [3:0] p = 0, pp = 0;
	reg [1:0] valid = 0;
	always @(posedge clk) begin
		p <= n;
		pp <= p;
		valid <= {valid, 1'b1};
	end
	always @(posedge clk, negedge rst, posedge rst2)
		if (!rst) n <= 0;
		else if (rst2) n <= 4;
		else begin
			n <= n + d;
			if (valid[0]) one: assert ($past(n) == p);
			if (valid[1]) two: assert ($past(n, 2) == pp);
			if (valid[0]) count: assert (n == $past(n) || n == $past(n) + 4'd1 || n == 0 || n == 4);
`ifdef WRONG
			wrong: assert ($past(n) == n);
`endif
		end
endmodule
