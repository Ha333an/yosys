//
// Yosys slang frontend
//
// Distributed under the terms of the ISC license, see LICENSE
//
// Translation of SVA sequences and properties to state machines
//
// The engine doesn't depend on the AST or on the netlist: conditions are made
// of numbered atoms. The user builds a property, and then calls `compile` to
// get the state machine which finds the ticks where an attempt fails.
//
// Sequences are regular expressions over ticks, and are advanced from one tick
// to the next one with partial derivatives (see `linear_form`). Properties are
// formulas, and are advanced by rewriting them to a formula on the current
// tick and formulas about the next tick (see `expand`). Each formula reached
// that way is a state. As an attempt of an assertion is in one state for each
// of its obligations, and as all the attempts have to succeed, the attempts
// can share the states: one bit per state is sufficient.
//
#pragma once
#include <cstdint>
#include <limits>
#include <map>
#include <optional>
#include <set>
#include <stdexcept>
#include <string>
#include <tuple>
#include <unordered_map>
#include <vector>

namespace slang_frontend {

class SvaEngine {
public:
	// Index of a hash-consed formula or sequence
	using Prop = int;
	using Seq = int;

	static constexpr uint32_t Unbounded = std::numeric_limits<uint32_t>::max();

	// The property is not supported; the message is for the user
	struct Unsupported : std::runtime_error {
		using std::runtime_error::runtime_error;
	};

	SvaEngine();

	// ---- Conditions (properties without any temporal operator)
	static constexpr Prop False = 0;
	static constexpr Prop True = 1;
	Prop atom(int id);
	bool is_condition(Prop p) const;

	// ---- Clocks
	//
	// Without a clock each step of the machine is a tick. A property with more
	// than one clock is advanced in smaller steps, and the ticks of each clock
	// are the steps where its atom holds. The conditions of a sequence then wait
	// for the next tick, which can be the current step. All the clocks are
	// expected to go on forever.
	//
	// Clock for the sequences which are built next, or `NoClock`
	static constexpr int NoClock = 0, Mixed = -1, NoTick = -2;
	Prop clock = NoClock;
	// `p` holds at the next tick of the clock, or now if there is a tick
	Prop prop_at(Prop clock, Prop p);
	// Clock of the first and last tick, and of all of them
	int first_clock(Seq s) const { return seqs[s].first_clock; }
	int last_clock(Seq s) const { return seqs[s].last_clock; }
	int common_clock(Seq s) const { return seqs[s].common_clock; }

	// ---- Sequences
	Seq seq_condition(Prop condition);
	Seq seq_empty();
	// A match of `b` starts one tick after the end of a match of `a`  (a ##1 b)
	Seq seq_concat(Seq a, Seq b);
	// A match of `b` starts at the end of a match of `a`  (a ##0 b)
	Seq seq_fusion(Seq a, Seq b);
	// a ##[min:max] b
	Seq seq_delay(Seq a, uint32_t min, uint32_t max, Seq b);
	// a[*min:max]
	Seq seq_repeat(Seq a, uint32_t min, uint32_t max);
	// condition[->min:max]
	Seq seq_goto(Prop condition, uint32_t min, uint32_t max);
	// condition[=min:max]
	Seq seq_nonconsecutive(Prop condition, uint32_t min, uint32_t max);
	Seq seq_or(Seq a, Seq b);
	Seq seq_and(Seq a, Seq b);
	Seq seq_intersect(Seq a, Seq b);
	Seq seq_throughout(Prop condition, Seq b);
	Seq seq_within(Seq a, Seq b);
	Seq seq_first_match(Seq a);
	bool seq_nullable(Seq a) const { return seqs[a].nullable; }

	// ---- Properties
	Prop prop_not(Prop p);
	Prop prop_and(Prop a, Prop b);
	Prop prop_or(Prop a, Prop b);
	// There is a match of `s` and `p` holds from its end  (s #-# p). A weak
	// sequence may also stay incomplete forever.
	Prop prop_exists(Seq s, Prop p, bool strong);
	// `p` holds from the end of all the matches of `s`  (s |-> p)
	Prop prop_forall(Seq s, Prop p);
	Prop prop_until(Prop a, Prop b, bool strong, bool with);
	Prop prop_accept_on(Prop condition, Prop p);
	Prop prop_reject_on(Prop condition, Prop p);

	// ---- State machine
	struct Edge {
		Prop condition;
		// Index of the next state
		int target;
	};

	struct State {
		// Conditions are over the atoms at the current tick
		Prop fail;
		std::vector<Edge> edges;
		// The state is part of a loop in which an attempt can't stay forever
		bool must_leave;
		// Number of states in the loop
		int loop_size;
		// The loop has strong and weak operators, see `Alternative`. These are
		// the alternatives of the state in that case.
		std::vector<int> alternatives = {};
	};

	// For the attempts which stay in a loop with strong and weak operators
	//
	// A state is a list of alternatives, and the attempt fails if all of them
	// do. A strong one fails if it stays forever, while a weak one has to fail
	// at some tick. An alternative fails if one of its obligations does, and
	// these are lists of alternatives again.
	struct Alternative {
		bool weak = false;
		// It fails at this tick
		Prop fail = 0;
		struct Obligation {
			Prop condition;
			std::vector<int> alternatives;
		};
		// If it doesn't fail and there is no obligation then it holds
		std::vector<Obligation> obligations = {};
	};

	struct Machine {
		std::vector<State> states;
		std::vector<Alternative> alternatives;
		// States of a new attempt
		std::vector<int> initial;
		bool has_liveness() const;
	};

	// `safety_only`: leave out `must_leave`, just the failures in finite time
	// are of interest
	Machine compile(Prop p, bool safety_only = false);
	// State machine for all the ends of the matches of a sequence: `fail` is
	// set at each of them, and not just at the first one of an attempt
	Machine compile_matches(Seq s);

	// Set if a weak sequence without an upper bound was negated. Only the
	// matches of the sequence are considered in that case.
	bool negated_weak_sequence = false;

	// ---- Structure of the conditions, to translate them to a netlist
	enum class Kind : uint8_t {
		False,
		True,
		Atom,
		NotAtom,
		And,
		Or,
		Next,
		Exists,
		Forall,
		Until,
		AcceptOn,
		RejectOn,
		At,
	};
	Kind kind(Prop p) const { return props[p].kind; }
	int atom_id(Prop p) const { return props[p].a; }
	const std::vector<Prop> &operands(Prop p) const { return props[p].args; }

	std::string text(Prop p) const;
	std::string seq_text(Seq s) const;

	size_t max_states = 4000;
	size_t max_work = 200000;
	size_t max_clauses = 256;

private:
	struct PropNode {
		Kind kind;
		int a = 0, b = 0;
		// Until: bit 0: strong, bit 1: with; Exists: bit 0: strong
		int flags = 0;
		std::vector<Prop> args;

		bool operator<(const PropNode &o) const
		{
			return std::tie(kind, a, b, flags, args) < std::tie(o.kind, o.a, o.b, o.flags, o.args);
		}
	};

	enum class SeqKind : uint8_t {
		Never,
		Empty,
		Condition,
		Concat,
		Fusion,
		Repeat,
		Or,
		And,
		Intersect,
		FirstMatch,
	};

	struct SeqNode {
		SeqKind kind;
		int a = 0, b = 0;
		uint32_t min = 0, max = 0;
		std::vector<Seq> args;
		bool nullable = false;
		// Limits for the length of the matches in ticks
		uint32_t min_length = 0, max_length = 0;
		int first_clock = NoTick, last_clock = NoTick, common_clock = NoTick;

		bool bounded() const { return max_length != Unbounded; }

		bool operator<(const SeqNode &o) const
		{
			return std::tie(kind, a, b, min, max, args) <
				   std::tie(o.kind, o.a, o.b, o.min, o.max, o.args);
		}
	};

	// A way to advance in a sequence by one tick: if `condition` holds then the
	// rest of the match is a match of `rest`, or the match ends if it is `End`.
	static constexpr Seq End = -1;
	struct Step {
		Prop condition;
		Seq rest;
	};

	std::vector<PropNode> props;
	std::map<PropNode, Prop> prop_ids;
	std::vector<SeqNode> seqs;
	std::map<SeqNode, Seq> seq_ids;
	std::unordered_map<Seq, std::vector<Step>> linear_forms;
	std::unordered_map<Prop, Prop> expansions;
	std::unordered_map<Prop, Prop> negations;
	std::unordered_map<Prop, Prop> clauses;
	std::map<std::tuple<Prop, int, bool>, Prop> cofactors;
	size_t work = 0;

	Seq never;

	void count_work();
	static int join_clocks(int a, int b);
	void set_clocks(SeqNode &node) const;
	bool is_weak(Prop p) const;
	void add_alternatives(Machine &machine, State &state, Prop clause, std::map<Prop, int> &ids);
	bool is_wait(const Edge &edge, int state);
	std::set<int> clock_atoms;
	Prop add_prop(PropNode node);
	Seq add_seq(SeqNode node);
	Prop make_nary(Kind kind, std::vector<Prop> args);
	void merge_windows(std::set<Prop> &args);
	Prop make_next(Prop p);
	Prop make_abort(Kind kind, Prop condition, Prop p);
	Seq make_seq_or(std::vector<Seq> args);

	const std::vector<Step> &linear_form(Seq s);
	std::vector<Step> compute_linear_form(Seq s);
	void merge_steps(std::vector<Step> &steps);

	Prop expand(Prop p);
	Prop abort_next(Kind kind, Prop condition, Prop expanded);
	Prop cofactor(Prop p, int atom, bool value);
	std::optional<int> find_atom(Prop p) const;
	Prop strip_next(Prop p);

	enum { PendingStrong = 1, PendingWeak = 2 };
	int pending(Prop p, bool top) const;

	Prop to_clauses(Prop p);
	void split(Prop p, std::vector<Prop> &out);
	void transitions(Prop expanded, Prop condition, Prop &fail, std::map<Prop, Prop> &next);
};

}; // namespace slang_frontend
