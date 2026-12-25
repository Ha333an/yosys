//
// Yosys slang frontend
//
// Copyright Martin Povišer <povik@cutebit.org>
// Distributed under the terms of the ISC license, see LICENSE
//
// clang-format off
#include <string>
#include <optional>
#include "slang/ast/ASTVisitor.h"
#include "slang/ast/Compilation.h"
#include "slang/ast/statements/MiscStatements.h"
#include "slang/ast/SemanticFacts.h"
#include "kernel/rtlil.h"
#include "slang/ast/expressions/AssertionExpr.h"
#include "slang/ast/symbols/BlockSymbols.h"
#include "slang/ast/symbols/MemberSymbols.h"
#include "slang/text/SourceLocation.h"
#include "slang/util/ScopeGuard.h"

#include "slang_frontend.h"
#include "statements.h"
#include "sva_engine.h"
#include "diag.h"

namespace slang_frontend {

using Prop = SvaEngine::Prop;
using Seq = SvaEngine::Seq;

// Raised once a diagnostic was emitted
struct SvaAbort {};

static const ast::AssertionInstanceExpression *get_instance(const ast::AssertionExpr &expr)
{
	if (!ast::SimpleAssertionExpr::isKind(expr.kind))
		return nullptr;
	auto &simple = expr.as<ast::SimpleAssertionExpr>();
	if (simple.expr.kind != ast::ExpressionKind::AssertionInstance)
		return nullptr;
	return &simple.expr.as<ast::AssertionInstanceExpression>();
}

// The parts of a property specification: clock, disable condition, and the
// property itself. They can be in a named property too.
struct PropertyParts {
	const ast::TimingControl *clocking = nullptr;
	const ast::Expression *disable = nullptr;
	const ast::AssertionExpr *body;

	PropertyParts(const ast::AssertionExpr &spec) : body(&spec)
	{
		while (true) {
			if (ast::ClockingAssertionExpr::isKind(body->kind)) {
				auto &expr = body->as<ast::ClockingAssertionExpr>();
				if (clocking)
					break; // checked later with the other nested clocks
				clocking = &expr.clocking;
				body = &expr.expr;
			} else if (ast::DisableIffAssertionExpr::isKind(body->kind)) {
				auto &expr = body->as<ast::DisableIffAssertionExpr>();
				if (disable)
					break;
				disable = &expr.condition;
				body = &expr.expr;
			} else if (auto instance = get_instance(*body)) {
				if (body->as<ast::SimpleAssertionExpr>().repetition || !is_plain(*instance))
					break;
				body = &instance->body;
			} else {
				break;
			}
		}
	}

	static bool is_plain(const ast::AssertionInstanceExpression &instance)
	{
		if (instance.isRecursiveProperty)
			return false;
		for (auto variable : instance.localVars)
			if (variable->getInitializer())
				return false;
		for (auto &[formal, arg] : instance.arguments)
			if (formal->isLocalVar())
				return false;
		return true;
	}
};

struct ClockFinder : public ast::ASTVisitor<ClockFinder, ast::VisitFlags::Expressions> {
	const ast::TimingControl *found = nullptr;

	void handle(const ast::ClockingAssertionExpr &expr)
	{
		if (!found)
			found = &expr.clocking;
	}
};

// Translates the AST of a property to the formulas of the engine
class PropertyTranslator {
public:
	SvaEngine engine;
	std::vector<ir::Net> atoms;

	PropertyTranslator(ProceduralContext &procedural, slang::SourceRange range, bool default_strong)
		: procedural(procedural), netlist(procedural.netlist), default_strong(default_strong), range(range)
	{}

	~PropertyTranslator() { forget_locals(0); }

	enum class Polarity { Positive, Negative, Unknown };
	bool allow_locals = false;

	Prop condition(const ast::Expression &expr)
	{
		return net_condition(netlist.ReduceBool(procedural.eval.sva(expr)));
	}

	Prop net_condition(ir::Net net)
	{
		if (net == Trit::S0)
			return SvaEngine::False;
		if (net == Trit::S1)
			return SvaEngine::True;
		for (size_t i = 0; i < atoms.size(); i++)
			if (atoms[i] == net)
				return engine.atom((int)i);
		atoms.push_back(net);
		return engine.atom((int)atoms.size() - 1);
	}

	// The polarity tells if the property is negated by the operators around it
	Prop property(const ast::AssertionExpr &expr, Polarity polarity)
	{
		RangeGuard guard(*this, expr);

		switch (expr.kind) {
		case ast::AssertionExprKind::Simple: {
			auto &simple = expr.as<ast::SimpleAssertionExpr>();
			if (auto instance = get_instance(expr); instance && !simple.repetition)
				return property(instance_body(*instance), polarity);
			if (!simple.repetition)
				return condition(simple.expr);
			return weak_or_strong(matched_sequence(expr, polarity), default_strong);
		}
		case ast::AssertionExprKind::SequenceConcat:
		case ast::AssertionExprKind::SequenceWithMatch:
		case ast::AssertionExprKind::FirstMatch:
			return weak_or_strong(matched_sequence(expr, polarity), default_strong);

		case ast::AssertionExprKind::StrongWeak: {
			auto &sw = expr.as<ast::StrongWeakAssertionExpr>();
			return weak_or_strong(matched_sequence(sw.expr, polarity),
								  sw.strength == ast::StrongWeakAssertionExpr::Strong);
		}
		case ast::AssertionExprKind::Clocking: {
			auto &clocking = expr.as<ast::ClockingAssertionExpr>();
			check_clock(clocking.clocking);
			return property(clocking.expr, polarity);
		}
		case ast::AssertionExprKind::Unary:
			return unary(expr.as<ast::UnaryAssertionExpr>(), polarity);
		case ast::AssertionExprKind::Binary:
			return binary(expr.as<ast::BinaryAssertionExpr>(), polarity);

		case ast::AssertionExprKind::Abort: {
			auto &abort = expr.as<ast::AbortAssertionExpr>();
			Prop cond = condition(abort.condition);
			Prop body = property(abort.expr, polarity);
			return abort.action == ast::AbortAssertionExpr::Accept
				? engine.prop_accept_on(cond, body) : engine.prop_reject_on(cond, body);
		}
		case ast::AssertionExprKind::Conditional: {
			auto &conditional = expr.as<ast::ConditionalAssertionExpr>();
			Prop cond = condition(conditional.condition);
			Prop if_true = property(conditional.ifExpr, polarity);
			Prop if_false = conditional.elseExpr ? property(*conditional.elseExpr, polarity) : SvaEngine::True;
			return if_else(cond, if_true, if_false);
		}
		case ast::AssertionExprKind::Case: {
			auto &case_ = expr.as<ast::CaseAssertionExpr>();
			ir::Value value = procedural.eval.sva(case_.expr);
			Prop ret = case_.defaultCase ? property(*case_.defaultCase, polarity) : SvaEngine::True;
			for (size_t i = case_.items.size(); i-- > 0;) {
				Prop cond = SvaEngine::False;
				for (auto item : case_.items[i].expressions)
					cond = engine.prop_or(cond, net_condition(
							netlist.Eq(value, procedural.eval.sva(*item))));
				ret = if_else(cond, property(*case_.items[i].body, polarity), ret);
			}
			return ret;
		}
		case ast::AssertionExprKind::DisableIff:
			unsupported("'disable iff' inside of a property");
		default:
			unsupported("unknown kind of property");
		}
	}

	Seq sequence(const ast::AssertionExpr &expr)
	{
		RangeGuard guard(*this, expr);

		switch (expr.kind) {
		case ast::AssertionExprKind::Simple: {
			auto &simple = expr.as<ast::SimpleAssertionExpr>();
			if (auto instance = get_instance(expr)) {
				NoAssignments guard(*this, simple.repetition.has_value());
				return repeat(sequence(instance_body(*instance)), simple.repetition);
			}

			Prop cond = condition(simple.expr);
			if (simple.repetition) {
				auto [min, max] = bounds(simple.repetition->range);
				switch (simple.repetition->kind) {
				case ast::SequenceRepetition::GoTo:
					return engine.seq_goto(cond, min, max);
				case ast::SequenceRepetition::Nonconsecutive:
					return engine.seq_nonconsecutive(cond, min, max);
				default:
					break;
				}
			}
			return repeat(engine.seq_condition(cond), simple.repetition);
		}
		case ast::AssertionExprKind::SequenceConcat: {
			std::optional<Seq> ret;
			for (auto &element : expr.as<ast::SequenceConcatExpr>().elements) {
				auto [min, max] = bounds(element.delay);
				Seq seq = sequence(*element.sequence);
				if (ret)
					ret = engine.seq_delay(*ret, min, max, seq);
				else if (max == 0)
					ret = seq;
				else
					ret = engine.seq_concat(engine.seq_repeat(
							engine.seq_condition(SvaEngine::True), min, max), seq);
			}
			return *ret;
		}
		case ast::AssertionExprKind::SequenceWithMatch: {
			auto &with_match = expr.as<ast::SequenceWithMatchExpr>();
			NoAssignments guard(*this, with_match.repetition.has_value());
			Seq seq = repeat(sequence(with_match.expr), with_match.repetition);
			return assignments(seq, with_match.matchItems);
		}
		case ast::AssertionExprKind::FirstMatch: {
			auto &first_match = expr.as<ast::FirstMatchAssertionExpr>();
			NoAssignments guard(*this, true);
			Seq seq = engine.seq_first_match(sequence(first_match.seq));
			if (!first_match.matchItems.empty())
				unsupported("assignment or call as part of first_match");
			return seq;
		}
		case ast::AssertionExprKind::Clocking: {
			auto &clocking = expr.as<ast::ClockingAssertionExpr>();
			check_clock(clocking.clocking);
			return sequence(clocking.expr);
		}
		case ast::AssertionExprKind::Binary: {
			auto &binary = expr.as<ast::BinaryAssertionExpr>();
			using Op = ast::BinaryAssertionOperator;
			NoAssignments guard(*this, true);
			if (binary.op == Op::Throughout) {
				Prop cond = property(binary.left, Polarity::Unknown);
				if (!engine.is_condition(cond))
					unsupported("sequence on the left side of 'throughout'");
				return engine.seq_throughout(cond, sequence(binary.right));
			}
			Seq left = sequence(binary.left), right = sequence(binary.right);
			switch (binary.op) {
			case Op::And: return engine.seq_and(left, right);
			case Op::Or: return engine.seq_or(left, right);
			case Op::Intersect: return engine.seq_intersect(left, right);
			case Op::Within: return engine.seq_within(left, right);
			default: unsupported("property operator inside of a sequence");
			}
		}
		default:
			unsupported("property used as a sequence");
		}
	}

	// `expr` holds without being vacuous: the antecedents of the implications
	// do match. This is what is of interest for cover statements.
	Prop non_vacuous(const ast::AssertionExpr &expr)
	{
		RangeGuard guard(*this, expr);

		if (auto instance = get_instance(expr);
				instance && !expr.as<ast::SimpleAssertionExpr>().repetition)
			return non_vacuous(instance_body(*instance));
		if (ast::ClockingAssertionExpr::isKind(expr.kind))
			return non_vacuous(expr.as<ast::ClockingAssertionExpr>().expr);
		if (ast::BinaryAssertionExpr::isKind(expr.kind)) {
			auto &binary = expr.as<ast::BinaryAssertionExpr>();
			using Op = ast::BinaryAssertionOperator;
			if (binary.op == Op::OverlappedImplication || binary.op == Op::NonOverlappedImplication)
				return engine.prop_exists(
					antecedent(binary.left, binary.op == Op::NonOverlappedImplication, Polarity::Unknown),
					non_vacuous(binary.right), true);
		}
		return SvaEngine::True;
	}

	void check_clock(const ast::TimingControl &clocking)
	{
		auto &timing = procedural.timing;
		if (timing.kind == ProcessTiming::EdgeTriggered && timing.triggers.size() == 1) {
			auto &trigger = timing.triggers[0];
			if (trigger.ast_node && trigger.ast_node->isEquivalentTo(clocking))
				return;
			if (ast::SignalEventControl::isKind(clocking.kind)) {
				auto &event = clocking.as<ast::SignalEventControl>();
				bool simple_edge = event.edge == ast::EdgeKind::PosEdge ||
						event.edge == ast::EdgeKind::NegEdge;
				if (simple_edge && !event.iffCondition && timing.background_enable == Trit::S1 &&
						(event.edge == ast::EdgeKind::PosEdge) == trigger.edge_polarity &&
						netlist.eval(event.expr).as_net() == trigger.signal)
					return;
			}
		}
		netlist.add_diag(diag::SVAMultiClockUnsupported, clocking.sourceRange);
		throw SvaAbort{};
	}

	const ast::AssertionExpr &instance_body(const ast::AssertionInstanceExpression &instance)
	{
		if (instance.isRecursiveProperty)
			unsupported("recursive property");
		if (!PropertyParts::is_plain(instance))
			unsupported("local variable with an initial value, or as an argument");
		return instance.body;
	}

	// Assignments to local variables at the end of the matches of a sequence
	//
	// The variable is replaced with a constant which can have any value, and
	// only the matches where the assigned value is equal to it are followed.
	// As the solver looks for a constant for which the property fails, this
	// covers all the values, but only if all the matches are of interest.
	Seq assignments(Seq seq, std::span<const ast::Expression *const> items)
	{
		for (auto item : items) {
			const ast::Symbol *symbol = nullptr;
			if (item->kind == ast::ExpressionKind::Assignment) {
				auto &assign = item->as<ast::AssignmentExpression>();
				if (!assign.isCompound() && ast::NamedValueExpression::isKind(assign.left().kind))
					symbol = &assign.left().as<ast::NamedValueExpression>().symbol;
			}
			if (!symbol || symbol->kind != ast::SymbolKind::LocalAssertionVar)
				unsupported("this kind of assignment or call attached to a sequence");
			if (!assignments_allowed)
				unsupported("assignment of a local variable at this place (only possible in assertions, "
							"on the left side of an implication, without repetition or operators other than ##)");
			if (procedural.eval.sva_locals.count(symbol))
				unsupported("more than one assignment of a local variable");

			ir::Value value = procedural.eval.sva(item->as<ast::AssignmentExpression>().right());
			auto &backend = *netlist.backend;
			ir::Value constant = backend.canvas->Anyconst(backend.new_id("sva_local"), (int)value.size());
			seq = engine.seq_fusion(seq, engine.seq_condition(net_condition(netlist.Eq(value, constant))));
			procedural.eval.sva_locals[symbol] = constant;
			locals.push_back(symbol);
		}
		return seq;
	}

	[[noreturn]] void unsupported(const char *what)
	{
		netlist.add_diag(diag::SVAFeatureUnsupported, range) << std::string_view(what);
		throw SvaAbort{};
	}

private:
	ProceduralContext &procedural;
	NetlistContext &netlist;
	// Meaning of a sequence without `strong` or `weak`
	bool default_strong;
	// Location for the diagnostics
	slang::SourceRange range;
	// Assignments of local variables are possible at the current place
	bool assignments_allowed = false;
	std::vector<const ast::Symbol *> locals;

	struct NoAssignments {
		PropertyTranslator &translator;
		bool saved;
		NoAssignments(PropertyTranslator &translator, bool active)
			: translator(translator), saved(translator.assignments_allowed)
		{
			if (active)
				translator.assignments_allowed = false;
		}
		~NoAssignments() { translator.assignments_allowed = saved; }
	};

	struct RangeGuard {
		PropertyTranslator &translator;
		slang::SourceRange saved;
		RangeGuard(PropertyTranslator &translator, const ast::AssertionExpr &expr)
			: translator(translator), saved(translator.range)
		{
			if (expr.syntax)
				translator.range = expr.syntax->sourceRange();
		}
		~RangeGuard() { translator.range = saved; }
	};

	static bool is_sequence(const ast::AssertionExpr &expr)
	{
		using Op = ast::BinaryAssertionOperator;
		switch (expr.kind) {
		case ast::AssertionExprKind::Simple:
			if (auto instance = get_instance(expr))
				return is_sequence(instance->body);
			return true;
		case ast::AssertionExprKind::SequenceConcat:
		case ast::AssertionExprKind::SequenceWithMatch:
		case ast::AssertionExprKind::FirstMatch:
			return true;
		case ast::AssertionExprKind::Clocking:
			return is_sequence(expr.as<ast::ClockingAssertionExpr>().expr);
		case ast::AssertionExprKind::Binary: {
			auto &binary = expr.as<ast::BinaryAssertionExpr>();
			switch (binary.op) {
			case Op::And:
			case Op::Or:
				return is_sequence(binary.left) && is_sequence(binary.right);
			case Op::Intersect:
			case Op::Throughout:
			case Op::Within:
				return true;
			default:
				return false;
			}
		}
		default:
			return false;
		}
	}

	static std::pair<uint32_t, uint32_t> bounds(const ast::SequenceRange &range)
	{
		return {range.min, range.max.value_or(SvaEngine::Unbounded)};
	}

	Prop weak_or_strong(Seq seq, bool strong)
	{
		return engine.prop_exists(seq, SvaEngine::True, strong);
	}

	Prop if_else(Prop cond, Prop if_true, Prop if_false)
	{
		return engine.prop_and(engine.prop_or(engine.prop_not(cond), if_true),
							   engine.prop_or(cond, if_false));
	}

	Seq repeat(Seq seq, const std::optional<ast::SequenceRepetition> &repetition)
	{
		if (!repetition)
			return seq;
		if (repetition->kind != ast::SequenceRepetition::Consecutive)
			unsupported("this repetition of a sequence");
		auto [min, max] = bounds(repetition->range);
		return engine.seq_repeat(seq, min, max);
	}

	// A sequence which spans from `min` to `max` ticks after the current one
	Seq later(uint32_t min, uint32_t max)
	{
		return engine.seq_concat(engine.seq_repeat(engine.seq_condition(SvaEngine::True), min, max),
								 engine.seq_condition(SvaEngine::True));
	}

	// Local variables are only visible in the property after the sequence
	// where they were assigned
	void forget_locals(size_t count)
	{
		while (locals.size() > count) {
			procedural.eval.sva_locals.erase(locals.back());
			locals.pop_back();
		}
	}

	struct LocalScope {
		PropertyTranslator &translator;
		size_t count;
		LocalScope(PropertyTranslator &translator)
			: translator(translator), count(translator.locals.size())
		{}
		~LocalScope() { translator.forget_locals(count); }
	};

	static Polarity opposite(Polarity polarity)
	{
		return polarity == Polarity::Positive ? Polarity::Negative :
			   polarity == Polarity::Negative ? Polarity::Positive : Polarity::Unknown;
	}

	// Sequence which has to match for the property to hold
	Seq matched_sequence(const ast::AssertionExpr &expr, Polarity polarity)
	{
		LocalScope scope(*this);
		return antecedent(expr, false, opposite(polarity));
	}

	// Sequence for which something has to hold after each of its matches, if
	// the polarity is positive
	Seq antecedent(const ast::AssertionExpr &expr, bool next_tick, Polarity polarity)
	{
		bool saved = assignments_allowed;
		assignments_allowed = allow_locals && polarity == Polarity::Positive;
		Seq seq = sequence(expr);
		assignments_allowed = saved;
		if (next_tick)
			seq = engine.seq_concat(seq, engine.seq_condition(SvaEngine::True));
		return seq;
	}

	Prop unary(const ast::UnaryAssertionExpr &expr, Polarity polarity)
	{
		using Op = ast::UnaryAssertionOperator;
		Prop body = property(expr.expr, expr.op == Op::Not ? opposite(polarity) : polarity);

		uint32_t min = 0, max = SvaEngine::Unbounded;
		if (expr.op == Op::NextTime || expr.op == Op::SNextTime) {
			// A single number is given as the range, or nothing
			min = max = expr.range ? expr.range->min : 1;
		} else if (expr.range) {
			std::tie(min, max) = bounds(*expr.range);
		}

		switch (expr.op) {
		case Op::Not:
			return engine.prop_not(body);
		case Op::NextTime:
		case Op::SNextTime:
		case Op::Always:
		case Op::SAlways:
			return engine.prop_forall(later(min, max), body);
		case Op::Eventually:
			return engine.prop_exists(later(min, max), body, false);
		case Op::SEventually:
			return engine.prop_exists(later(min, max), body, true);
		}
		unsupported("unknown property operator");
	}

	Prop binary(const ast::BinaryAssertionExpr &expr, Polarity polarity)
	{
		using Op = ast::BinaryAssertionOperator;
		LocalScope scope(*this);

		switch (expr.op) {
		case Op::Intersect:
		case Op::Throughout:
		case Op::Within:
			return weak_or_strong(matched_sequence(expr, polarity), default_strong);
		case Op::OverlappedImplication:
		case Op::NonOverlappedImplication: {
			Seq seq = antecedent(expr.left, expr.op == Op::NonOverlappedImplication, polarity);
			return engine.prop_forall(seq, property(expr.right, polarity));
		}
		case Op::OverlappedFollowedBy:
		case Op::NonOverlappedFollowedBy: {
			Seq seq = antecedent(expr.left, expr.op == Op::NonOverlappedFollowedBy, opposite(polarity));
			return engine.prop_exists(seq, property(expr.right, polarity), true);
		}
		default:
			break;
		}

		if ((expr.op == Op::And || expr.op == Op::Or) && is_sequence(expr)) {
			// The result is the same as with two properties, unless there
			// is an empty match
			if (engine.seq_nullable(sequence(expr.left)) || engine.seq_nullable(sequence(expr.right)))
				return weak_or_strong(matched_sequence(expr, polarity), default_strong);
		}

		Polarity left_polarity = polarity, right_polarity = polarity;
		if (expr.op == Op::Implies)
			left_polarity = opposite(polarity);
		if (expr.op == Op::Iff)
			left_polarity = right_polarity = Polarity::Unknown;
		Prop left = property(expr.left, left_polarity), right = property(expr.right, right_polarity);
		switch (expr.op) {
		case Op::And: return engine.prop_and(left, right);
		case Op::Or: return engine.prop_or(left, right);
		case Op::Implies: return engine.prop_or(engine.prop_not(left), right);
		case Op::Iff: return if_else(left, right, engine.prop_not(right));
		case Op::Until: return engine.prop_until(left, right, false, false);
		case Op::SUntil: return engine.prop_until(left, right, true, false);
		case Op::UntilWith: return engine.prop_until(left, right, false, true);
		case Op::SUntilWith: return engine.prop_until(left, right, true, true);
		default: unsupported("unknown property operator");
		}
	}
};

// The netlist of a state machine
class MachineBuilder {
public:
	// Failure of an attempt in this tick
	ir::Net fail = Trit::S0;
	// There is an attempt which could fail
	ir::Net fail_enable = Trit::S0;

	MachineBuilder(PropertyTranslator &translator, const SvaEngine::Machine &machine,
				   ProceduralContext &procedural, ir::Net start, ir::Net disable)
		: translator(translator), engine(translator.engine), machine(machine),
		  procedural(procedural), netlist(procedural.netlist), disable(disable)
	{
		size_t count = machine.states.size();
		std::vector<bool> is_initial(count, false), has_register(count, false);
		for (auto i : machine.initial)
			is_initial[i] = true;
		for (auto &state : machine.states)
			for (auto &edge : state.edges)
				has_register[edge.target] = true;

		std::vector<int> register_index(count, -1);
		int width = 0;
		for (size_t i = 0; i < count; i++)
			if (has_register[i])
				register_index[i] = width++;

		ir::Value registers;
		if (width > 0)
			registers = netlist.add_placeholder_signal(width, "sva_state");

		for (size_t i = 0; i < count; i++) {
			ir::Net net = is_initial[i] ? start : ir::Net(Trit::S0);
			if (has_register[i])
				net = netlist.LogicOr(net, ir::Net(registers[register_index[i]]));
			active.push_back(net);
		}

		std::vector<ir::Net> next(count, Trit::S0);
		for (size_t i = 0; i < count; i++) {
			auto &state = machine.states[i];
			for (auto &edge : state.edges)
				next[edge.target] = netlist.LogicOr(next[edge.target],
						netlist.LogicAnd(active[i], condition(edge.condition)));
			if (state.fail != SvaEngine::False) {
				fail = netlist.LogicOr(fail, netlist.LogicAnd(active[i], condition(state.fail)));
				fail_enable = netlist.LogicOr(fail_enable, active[i]);
			}
		}

		ir::Value next_value;
		for (size_t i = 0; i < count; i++)
			if (has_register[i])
				next_value.append(next[i]);
		if (width > 0)
			add_registers(registers, next_value);
	}

	struct Liveness {
		// If `enable` holds then `reached` has to hold at that tick or later
		ir::Net enable, reached;
	};

	// Conditions for the attempts not to stay in a loop forever. If `universal`
	// is set then the conditions must not depend on any free choice.
	std::vector<Liveness> liveness(bool universal)
	{
		std::vector<Liveness> ret;
		std::vector<int> others;

		for (size_t i = 0; i < machine.states.size(); i++) {
			auto &state = machine.states[i];
			if (!state.must_leave)
				continue;
			if (state.loop_size != 1) {
				others.push_back((int)i);
				continue;
			}
			// All the attempts in this state leave it at the same time
			ir::Net stay = Trit::S0;
			for (auto &edge : state.edges)
				if (edge.target == (int)i)
					stay = condition(edge.condition);
			ret.push_back(finish_liveness(active[i], netlist.LogicAnd(active[i], stay)));
		}

		if (others.empty())
			return ret;
		if (universal)
			translator.unsupported("assumption of this property without a time limit");

		// Attempts can enter and leave these states at different times. Follow
		// a single one of them, which the solver is free to choose.
		int width = (int)others.size();
		std::map<int, int> index;
		for (int i = 0; i < width; i++)
			index[others[i]] = i;

		ir::Value token = netlist.add_placeholder_signal(width, "sva_token");
		ir::Net idle = netlist.LogicNot(netlist.ReduceBool(token));
		std::vector<ir::Net> next(width, Trit::S0);
		ir::Net alive = Trit::S0;
		for (int i = 0; i < width; i++) {
			ir::Net pick = netlist.LogicAnd(idle, netlist.LogicAnd(active[others[i]], any_value()));
			idle = netlist.LogicAnd(idle, netlist.LogicNot(pick));
			ir::Net here = netlist.LogicOr(ir::Net(token[i]), pick);
			alive = netlist.LogicOr(alive, here);
			for (auto &edge : machine.states[others[i]].edges) {
				auto it = index.find(edge.target);
				if (it == index.end())
					continue;
				ir::Net go = netlist.LogicAnd(here,
						netlist.LogicAnd(condition(edge.condition), any_value()));
				here = netlist.LogicAnd(here, netlist.LogicNot(go));
				next[it->second] = netlist.LogicOr(next[it->second], go);
			}
		}
		ir::Value next_value;
		for (auto net : next)
			next_value.append(net);
		add_registers(token, next_value);
		ret.push_back(finish_liveness(alive, netlist.ReduceBool(next_value)));
		return ret;
	}

	ir::Net condition(Prop prop)
	{
		auto found = conditions.find(prop);
		if (found != conditions.end())
			return found->second;

		ir::Net ret;
		switch (engine.kind(prop)) {
		case SvaEngine::Kind::False: ret = Trit::S0; break;
		case SvaEngine::Kind::True: ret = Trit::S1; break;
		case SvaEngine::Kind::Atom: ret = translator.atoms.at(engine.atom_id(prop)); break;
		case SvaEngine::Kind::NotAtom:
			ret = netlist.LogicNot(translator.atoms.at(engine.atom_id(prop)));
			break;
		case SvaEngine::Kind::And:
			ret = Trit::S1;
			for (auto arg : engine.operands(prop))
				ret = netlist.LogicAnd(ret, condition(arg));
			break;
		case SvaEngine::Kind::Or:
			ret = Trit::S0;
			for (auto arg : engine.operands(prop))
				ret = netlist.LogicOr(ret, condition(arg));
			break;
		default:
			log_abort();
		}
		conditions[prop] = ret;
		return ret;
	}

private:
	PropertyTranslator &translator;
	SvaEngine &engine;
	const SvaEngine::Machine &machine;
	ProceduralContext &procedural;
	NetlistContext &netlist;
	ir::Net disable;
	std::vector<ir::Net> active;
	std::map<Prop, ir::Net> conditions;

	ir::Net any_value()
	{
		return ir::Net(netlist.backend->canvas->Anyseq(netlist.backend->new_id("sva_choice"), 1).as_bit());
	}

	Liveness finish_liveness(ir::Net enable, ir::Net stay)
	{
		// `reached` only counts at the ticks of the clock
		ir::Net reached = netlist.LogicAnd(procedural.timing.background_enable,
				netlist.LogicOr(netlist.LogicNot(stay), disable));
		return {enable, reached};
	}

	void add_registers(ir::Value q, ir::Value d)
	{
		auto &timing = procedural.timing;
		auto &trigger = timing.triggers[0];
		auto name = netlist.backend->new_id("sva_state");
		if (disable == Trit::S0)
			netlist.add_dffe(name, trigger.signal, timing.background_enable, d, q,
							 trigger.edge_polarity, true);
		else
			// The attempts are disabled even if it is between two ticks
			netlist.add_aldffe(name, trigger.signal, timing.background_enable, disable, d, q,
							   TritVector(Trit::S0, q.size()), trigger.edge_polarity, true, true);
		netlist.set_initialization(q, TritVector(Trit::S0, q.size()));
	}
};

// Process a 'concurrent assertion'
//
// The clock is part of the procedural context.
static void process_property(const ast::ConcurrentAssertionStatement &statement,
							 const ast::StatementBlockSymbol *block,
							 ProceduralContext &procedural, const PropertyParts &parts,
							 const ast::Expression *default_disable)
{
	auto &netlist = procedural.netlist;

	bool cover = false;
	std::string flavor;
	switch (statement.assertionKind) {
	case ast::AssertionKind::Assert:        flavor = "assert"; break;
	case ast::AssertionKind::Restrict:
	case ast::AssertionKind::Assume:        flavor = "assume"; break;
	case ast::AssertionKind::CoverSequence:
	case ast::AssertionKind::CoverProperty: flavor = "cover"; cover = true; break;
	default:                                netlist.add_diag(diag::AssertionUnsupported, statement.sourceRange); return;
	}

	slang::SourceRange range = parts.body->syntax ? parts.body->syntax->sourceRange() : statement.sourceRange;
	auto add_warning = [&](slang::DiagCode code) { netlist.add_diag(code, range); };

	// The attempts start each time the statement is reached
	ir::Net start = procedural.case_enable();

	// The extracted switch needs to live until the end of the function to
	// be picked up by set_effects_trigger
	std::optional<SwitchHelper> switch_;
	auto guard = slang::ScopeGuard([&] {
		if (switch_.has_value()) {
			switch_->exit_branch();
			switch_->finish(netlist);
		}
	});
	ir::Net disable = Trit::S0;
	const ast::Expression *disable_expr = parts.disable ? parts.disable : default_disable;
	if (disable_expr) {
		disable = netlist.ReduceBool(procedural.eval.sva(*disable_expr));
		switch_.emplace(procedural, disable);
		switch_->enter_branch({Trit::S0});
	}

	std::string cell_name;
	if (block && unwrap_statement(block->tryGetStatement()) == &statement && !block->name.empty()) {
		// If we are the sole statement in a block, use the block's label
		cell_name = netlist.id(*block);
	} else {
		cell_name = netlist.backend->new_id();
	}

	auto add_check = [&](auto name, std::string flavor, ir::Net a) {
		auto cell = netlist.backend->canvas->addCell(std::move(name), ID($check));
		procedural.set_effects_trigger(cell);
		cell->setParam(ID::FLAVOR, flavor);
		cell->setParam(ID::FORMAT, std::string(""));
		cell->setParam(ID::ARGS_WIDTH, 0);
		cell->setParam(ID::PRIORITY, --procedural.effects_priority);
		cell->setPort(ID::ARGS, {});
		cell->setPort(ID::A, {a});
		transfer_attrs(netlist, statement, cell);
		return cell;
	};

	PropertyTranslator translator(procedural, range, cover);
	auto &engine = translator.engine;

	try {
		// A cover statement is negated, see below. The constants for the local
		// variables would weaken an assumption.
		using Polarity = PropertyTranslator::Polarity;
		translator.allow_locals = flavor != "assume";
		Prop prop = translator.property(*parts.body, cover ? Polarity::Negative : Polarity::Positive);
		if (cover)
			prop = engine.prop_and(prop, translator.non_vacuous(*parts.body));
		bool negated_weak_sequence = engine.negated_weak_sequence;

		// A cover statement is hit where the negated property would fail
		auto machine = engine.compile(cover ? engine.prop_not(prop) : prop, cover);

		bool has_registers = false, can_fail = false;
		for (auto &state : machine.states) {
			has_registers |= !state.edges.empty();
			can_fail |= state.fail != SvaEngine::False;
		}

		if (engine.is_condition(prop)) {
			MachineBuilder builder(translator, {}, procedural, start, disable);
			add_check(cell_name, flavor, builder.condition(prop));
			return;
		}

		if (has_registers && (procedural.timing.kind != ProcessTiming::EdgeTriggered ||
				procedural.timing.triggers.size() != 1 || !procedural.timing_matches_process)) {
			add_warning(diag::SVARequiresClock);
			return;
		}

		if (cover && !can_fail)
			add_warning(diag::SVANeverCovered);
		if (!cover && negated_weak_sequence)
			add_warning(diag::SVANegatedWeakSequence);
		if (!cover && machine.has_liveness())
			add_warning(diag::SVALiveness);
		else if (!can_fail && !cover && prop != SvaEngine::True)
			add_warning(diag::SVANeverFails);

		MachineBuilder builder(translator, machine, procedural, start, disable);

		std::vector<MachineBuilder::Liveness> liveness;
		if (!cover)
			liveness = builder.liveness(flavor == "assume");

		auto add_with_enable = [&](auto name, std::string flavor, ir::Net a, ir::Net enable) {
			auto cell = add_check(std::move(name), flavor, a);
			// Attempts go on after the statement was reached, so the enable
			// of the statement itself is not the right one here
			procedural.timing.extract_trigger(netlist, cell,
					netlist.LogicAnd(enable, netlist.LogicNot(disable)));
		};

		if (cover)
			add_with_enable(cell_name, flavor, builder.fail, Trit::S1);
		else if (can_fail || liveness.empty())
			add_with_enable(cell_name, flavor, netlist.LogicNot(builder.fail), builder.fail_enable);
		for (auto &item : liveness) {
			std::string live_flavor = flavor == "assume" ? "fair" : "live";
			if (can_fail || &item != &liveness.front())
				add_with_enable(netlist.backend->canvas->uniquify(cell_name + "_live"), live_flavor,
								item.reached, item.enable);
			else
				add_with_enable(cell_name, live_flavor, item.reached, item.enable);
		}
	} catch (const SvaEngine::Unsupported &error) {
		netlist.add_diag(diag::SVAFeatureUnsupported, range) << std::string_view(error.what());
	} catch (const SvaAbort &) {
		// The diagnostic was emitted already
	}
}

// Value of `seq.triggered`: there is a match of the sequence which ends in
// this tick, no matter when it started
ir::Value sva_sequence_triggered(EvalContext &eval, const ast::CallExpression &call)
{
	auto &netlist = eval.netlist;
	auto procedural = eval.procedural;

	if (!procedural || procedural->timing.kind != ProcessTiming::EdgeTriggered ||
			procedural->timing.triggers.size() != 1 || !procedural->timing_matches_process) {
		netlist.add_diag(diag::SVARequiresClock, call.sourceRange);
		return ir::Net(Trit::S0);
	}

	PropertyTranslator translator(*procedural, call.sourceRange, false);
	auto &engine = translator.engine;
	try {
		auto &instance = call.arguments()[0]->as<ast::AssertionInstanceExpression>();
		Seq seq = translator.sequence(translator.instance_body(instance));
		auto machine = engine.compile(engine.prop_forall(seq, SvaEngine::False), true);
		MachineBuilder builder(translator, machine, *procedural, Trit::S1, Trit::S0);
		return builder.fail;
	} catch (const SvaEngine::Unsupported &error) {
		netlist.add_diag(diag::SVAFeatureUnsupported, call.sourceRange) << std::string_view(error.what());
	} catch (const SvaAbort &) {
		// The diagnostic was emitted already
	}
	return ir::Net(Trit::S0);
}

static const ast::Expression *find_default_disable(NetlistContext &netlist, const ast::Scope *scope)
{
	return netlist.compilation.getDefaultDisable(scope ? *scope : netlist.realm);
}

void process_sva_property(const ast::ConcurrentAssertionStatement &statement,
						  const ast::StatementBlockSymbol *block,
						  ProceduralContext &procedural, const ast::AssertionExpr &top_expr)
{
	auto &netlist = procedural.netlist;
	PropertyParts parts(top_expr);

	if (parts.clocking) {
		// The clock was given explicitly, it has to be the one of the procedure
		PropertyTranslator translator(procedural, statement.sourceRange, false);
		try {
			translator.check_clock(*parts.clocking);
		} catch (const SvaAbort &) {
			return;
		}
	}

	process_property(statement, block, procedural, parts,
					 find_default_disable(netlist, block ? block->getParentScope() : nullptr));
}

void process_freestanding_sva_property(NetlistContext &netlist,
									   const ast::ConcurrentAssertionStatement &statement,
									   const ast::StatementBlockSymbol *block,
									   const ast::Scope *scope)
{
	PropertyParts parts(statement.propertySpec);
	const ast::TimingControl *clocking = parts.clocking;

	if (!clocking) {
		ClockFinder finder;
		parts.body->visit(finder);
		clocking = finder.found;
	}
	if (!clocking) {
		auto symbol = netlist.compilation.getDefaultClocking(scope ? *scope : netlist.realm);
		if (symbol && ast::ClockingBlockSymbol::isKind(symbol->kind))
			clocking = &symbol->as<ast::ClockingBlockSymbol>().getEvent();
	}

	ProcessTiming timing(clocking ? ProcessTiming::EdgeTriggered : ProcessTiming::Implicit);

	if (clocking) {
		if (!ast::SignalEventControl::isKind(clocking->kind)) {
			netlist.add_diag(diag::UnsupportedSVAFeature, clocking->sourceRange);
			return;
		}

		const auto &signal_event = clocking->as<ast::SignalEventControl>();

		switch (signal_event.edge) {
		case ast::EdgeKind::None:
			netlist.add_diag(diag::SVAClockingRequiresEdge, signal_event.sourceRange);
			return;

		case ast::EdgeKind::PosEdge:
		case ast::EdgeKind::NegEdge:
			timing.triggers.push_back(ProcessTiming::Sensitivity {
				.signal = netlist.eval(signal_event.expr).as_net(),
				.edge_polarity = (signal_event.edge == ast::EdgeKind::PosEdge),
				.ast_node = clocking
			});
			break;

		case ast::EdgeKind::BothEdges:
			netlist.add_diag(diag::BothEdgesUnsupported, signal_event.sourceRange);
			return;
		}

		if (signal_event.iffCondition)
			timing.background_enable = netlist.ReduceBool(netlist.eval(*signal_event.iffCondition));
	}

	ProceduralContext procedure(netlist, timing);
	process_property(statement, block, procedure, parts, find_default_disable(netlist, scope));

	RTLIL::Process *rtlil_proc = netlist.backend->canvas->addProcess(netlist.backend->new_id());
	transfer_attrs(netlist, statement, rtlil_proc);
#ifndef SLANG_MUX_LOWERING
	procedure.copy_case_tree_into(rtlil_proc->root_case);
#endif
}

};
