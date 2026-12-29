# SystemVerilog assertions with `read_slang`

This guide describes the assertion support of this fork (branch `sva`). The official version of Yosys accepts only
plain expressions in concurrent assertions.

## A first example

`fifo_count.sv`:

```systemverilog
module fifo_count (input clk, input rst, input push, input pop);
	reg [2:0] count = 0;
	wire do_push = push && count != 4;
	wire do_pop = pop && count != 0;

	always @(posedge clk)
		if (rst) count <= 0;
		else count <= count + do_push - do_pop;

	default clocking @(posedge clk); endclocking
	default disable iff (rst);

	a_bound: assert property (count <= 4);
	a_push: assert property (do_push && !do_pop |=> count == $past(count) + 3'd1);
	a_full: assert property (push [*4] |=> count != 0);
	c_full: cover property (count == 4);
endmodule
```

`fifo_count.sby`:

```
[tasks]
bmc
cover

[options]
bmc: mode bmc
cover: mode cover
depth 20

[engines]
smtbmc

[script]
read_slang --top fifo_count fifo_count.sv
prep -top fifo_count

[files]
fifo_count.sv
```

Run it with `sby -f fifo_count.sby`.

`read_slang` is built in. The line `plugin -i slang` of scripts for the separate plugin is not needed, but accepted.

## What is supported

**Statements:** `assert property`, `assume property`, `restrict property`, `cover property` and `cover sequence`, with
named `sequence` and `property` declarations and their arguments.

**Sequences:**

- delays `##n`, `##[m:n]`, `##[m:$]`
- repetitions `[*n]`, `[*m:n]`, and `[->n]`, `[=n]` of a Boolean expression
- `and`, `or`, `intersect`, `within`, `throughout` (with a Boolean expression on the left), `first_match`
- `.triggered` and `.matched`
- local variables

**Properties:**

- `|->`, `|=>`, `#-#`, `#=#`
- `not`, `and`, `or`, `implies`, `iff`, `if ... else`, `case`
- `nexttime`, `always`, `eventually`, `until`, `until_with`, and their strong forms
- `strong(...)`, `weak(...)`
- `accept_on`, `reject_on` and their synchronous forms

**Clocks and resets:** `@(posedge clk)`, `default clocking`, clocking blocks, `disable iff`, `default disable iff`.

**Sampled value functions:** `$past`, `$rose`, `$fell`, `$stable`, `$changed`, `$sampled`.
`$past` does not accept its gating and clocking arguments.

## More than one clock

A property with more than one clock needs the clocks to be part of the model. Add `multiclock on` to the options:

```
[options]
mode bmc
multiclock on
```

```systemverilog
assert property (@(posedge clk_a) req |=> @(posedge clk_b) ack);
```

Between different clocks only `##0` and `##1` are possible.

## Properties without a time limit

`s_eventually`, `strong(...)` and `s_until` can only fail on an endless run. To check them use the mode `live`:

```
[options]
mode live

[engines]
aiger suprove
```

```systemverilog
assume property (s_eventually go);
assert property (pend |-> s_eventually !pend);
```

The other modes do not check that such a property is ever satisfied, and `read_slang` warns about it.

## Restrictions

`read_slang` stops with an error for:

- recursive properties
- `disable iff` nested inside of another property (at the top of a named property it works)
- a sequence on the left side of `throughout`
- `[->]` and `[=]` of a sequence
- assignments or calls attached to a sequence, except the assignment of a local variable
- local variables with an initial value, or declared as a `local input` or `local inout` argument (passing a local
  variable to an untyped argument works); more than one assignment of a local variable;
  assignments in assumptions, on the right side of an implication or inside of a repetition or an operator other
  than `##`
- some assumptions of properties without a time limit
- a property over several cycles without any clock

A property within one cycle and without any clock is accepted without a warning, and checked without a clock. Give
every assertion a clock edge, or use `default clocking`.

**Final blocks:** an assertion in a `final` block, like the macro `ASSERT_FINAL` of some libraries, is meant for the
end of a simulation, e.g. that a queue is empty then. A proof has no such end, so these assertions are not checked, and
each one gives a warning. With `read_slang --final-assertions` they are checked in every cycle. Use that only if they
have to hold at any time: a correct design can fail otherwise. `$test$plusargs` is false in these blocks, and tasks
like `$display` do nothing.

Two more warnings are worth reading:

- a negated sequence without an upper bound only reports a match of the sequence
- an assertion is removed because `SYNTHESIS` is defined
