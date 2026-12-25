interface intf; logic foo; logic [1:0] bar; modport mp (input foo, bar); endinterface
module top(input logic clk, intf.mp i, input logic \odd-name );
	logic q = 0;
	always @(posedge clk) q <= i.foo && i.bar == 2 && \odd-name ;
	always @* a: assert (!q);
endmodule
