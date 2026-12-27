module lut_table_size(input clk, input [3:0] a, output [3:0] y, output reg q, output r);
	parameter [31:0] T2 = 0;
	parameter [31:0] T3 = 0;
	parameter N2 = 4;
	parameter N3 = 8;

	// The table has N2 or N3 bits, the cells need 4 and 8 bits
	\$lut #(.WIDTH(2), .LUT(T2[N2-1:0])) l0 (.A(a[1:0]), .Y(y[0]));
	\$lut #(.WIDTH(3), .LUT(T3[N3-1:0])) l1 (.A({a[3:2], y[0]}), .Y(y[1]));
	\$lut #(.WIDTH(1), .LUT(1'b1)) l2 (.A(a[3]), .Y(y[2]));
	\$lut #(.WIDTH(2), .LUT(T2[N2-1:0])) l3 (.A({y[1], a[0]}), .Y(y[3]));

	// An inverter in front of a register that feeds a LUT, and one behind it
	reg p, s;
	wire d, e, n;
	\$lut #(.WIDTH(1), .LUT(2'b01)) l4 (.A(a[0]), .Y(d));
	\$lut #(.WIDTH(2), .LUT(T2[N2-1:0])) l5 (.A({p, a[1]}), .Y(r));
	\$lut #(.WIDTH(2), .LUT(T2[N2-1:0])) l6 (.A(a[2:1]), .Y(e));
	\$lut #(.WIDTH(1), .LUT(2'b01)) l7 (.A(s), .Y(n));
	always @(posedge clk) begin
		p <= d;
		s <= e;
		q <= n;
	end
endmodule
