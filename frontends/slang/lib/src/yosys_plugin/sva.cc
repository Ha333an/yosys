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
// The clock event of a clocking block if it is used as the event, as in `@(cb)`
static const ast::TimingControl &resolve_clock(const ast::TimingControl &clocking)
{
	if (auto event = clocking.as_if<ast::SignalEventControl>()) {
		auto symbol = event->expr.getSymbolReference();
		if (symbol && ast::ClockingBlockSymbol::isKind(symbol->kind) && !event->iffCondition &&
				event->edge == ast::EdgeKind::None)
			return symbol->as<ast::ClockingBlockSymbol>().getEvent();
	}
	return clocking;
}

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
				clocking = &resolve_clock(expr.clocking);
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

// Is this a call of the method `triggered` or `matched` of a sequence?
static const ast::AssertionInstanceExpression *get_sequence_method(const ast::Expression &expr, bool &matched)
{
	if (expr.kind != ast::ExpressionKind::Call)
		return nullptr;
	auto &call = expr.as<ast::CallExpression>();
	auto name = call.getSubroutineName();
	matched = name == "matched";
	if (!call.isSystemCall() || (!matched && name != "triggered") || call.arguments().size() != 1 ||
			call.arguments()[0]->kind != ast::ExpressionKind::AssertionInstance)
		return nullptr;
	return &call.arguments()[0]->as<ast::AssertionInstanceExpression>();
}

// Finds the clocks inside of a property
struct ClockFinder : public ast::ASTVisitor<ClockFinder, ast::VisitFlags::AllGood> {
	std::vector<const ast::TimingControl *> found;
	// Signals of clocking blocks, with the clock given to $past etc.
	std::vector<std::pair<const ast::ValueExpressionBase *, const ast::TimingControl *>> clock_vars;
	const ast::TimingControl *call_clock = nullptr;
	bool has_matched = false;
	int depth = 0;

	void handle(const ast::ValueExpressionBase &expr)
	{
		if (ast::ClockVarSymbol::isKind(expr.symbol.kind))
			clock_vars.push_back({&expr, call_clock});
	}

	void handle(const ast::ClockingAssertionExpr &expr)
	{
		found.push_back(&resolve_clock(expr.clocking));
		visitDefault(expr);
	}

	void handle(const ast::AssertionInstanceExpression &expr)
	{
		// Recursive properties are rejected later
		if (expr.isRecursiveProperty || depth > 100)
			return;
		depth++;
		expr.body.visit(*this);
		depth--;
	}

	void handle(const ast::CallExpression &expr)
	{
		bool matched;
		if (auto instance = get_sequence_method(expr, matched)) {
			has_matched |= matched;
			handle(*instance);
		} else if (!expr.isSystemCall()) {
			visitDefault(expr);
		} else {
			// Not the clocking events of $past etc.
			auto outer = call_clock;
			for (auto arg : expr.arguments())
				if (arg->kind == ast::ExpressionKind::ClockingEvent)
					call_clock = &resolve_clock(arg->as<ast::ClockingEventExpression>().timingControl);
			for (auto arg : expr.arguments())
				if (arg->kind != ast::ExpressionKind::ClockingEvent)
					arg->visit(*this);
			call_clock = outer;
		}
	}
};

std::optional<ir::Net> SvaGlobalClock::tick(const ast::TimingControl &event)
{
	auto &clocking = resolve_clock(event);
	for (auto &[known, net] : clocks)
		if (known == &clocking || known->isEquivalentTo(clocking))
			return net;

	ir::Net ret = Trit::S0;
	if (clocking.kind == ast::TimingControlKind::EventList) {
		for (auto event : clocking.as<ast::EventListControl>().events) {
			auto net = tick(*event);
			if (!net)
				return {};
			ret = netlist.LogicOr(ret, *net);
		}
	} else if (clocking.kind == ast::TimingControlKind::SignalEvent) {
		auto &event = clocking.as<ast::SignalEventControl>();
		ir::Value value = netlist.eval(event.expr);
		if (event.edge != ast::EdgeKind::None)
			value = ir::Value(ir::Net(value[0]));
		// There is no edge in the first step, as with the other registers
		std::optional<Trit> init;
		if (event.edge == ast::EdgeKind::PosEdge)
			init = Trit::S1;
		if (event.edge == ast::EdgeKind::NegEdge)
			init = Trit::S0;
		ir::Value before = netlist.add_placeholder_signal(value.size(), "sva_clock");
		add_ff(value, before, init);
		switch (event.edge) {
		case ast::EdgeKind::PosEdge:
			ret = netlist.LogicAnd(ir::Net(value[0]), netlist.LogicNot(ir::Net(before[0])));
			break;
		case ast::EdgeKind::NegEdge:
			ret = netlist.LogicAnd(netlist.LogicNot(ir::Net(value[0])), ir::Net(before[0]));
			break;
		default: {
			ir::Value started = netlist.add_placeholder_signal(1, "sva_started");
			add_ff(ir::Value(ir::Net(Trit::S1)), started, Trit::S0);
			ret = netlist.LogicAnd(ir::Net(started[0]), netlist.LogicNot(netlist.Eq(value, before)));
			break;
		}
		}
		if (event.iffCondition)
			ret = netlist.LogicAnd(ret, sampled(netlist.ReduceBool(netlist.eval(*event.iffCondition))));
	} else {
		netlist.add_diag(diag::SVAClockingRequiresEdge, clocking.sourceRange);
		return {};
	}
	clocks.push_back({&clocking, ret});
	return ret;
}

std::vector<ir::Net> SvaGlobalClock::ticks() const
{
	std::vector<ir::Net> ret;
	for (auto &[clocking, net] : clocks)
		ret.push_back(net);
	return ret;
}

void SvaGlobalClock::add_ff(ir::Value d, ir::Value q, std::optional<Trit> init)
{
	auto &backend = *netlist.backend;
	auto cell = backend.canvas->addFf(backend.new_id("sva_ff"), d, q);
	cell->set_bool_attribute(ID(trg_on_gclk));
	if (attribute_source && attribute_source->syntax)
		transfer_attrs(netlist, *attribute_source, cell);
	if (init)
		netlist.set_initialization(q, TritVector(*init, q.size()));
}

ir::Net SvaGlobalClock::sampled(ir::Net net)
{
	if (net == Trit::S0 || net == Trit::S1)
		return net;
	for (auto &[known, ret] : sampled_nets)
		if (known == net)
			return ret;
	ir::Value ret = netlist.add_placeholder_signal(1, "sva_sampled");
	// There is no tick in the first step, the initial value doesn't matter
	add_ff(ir::Value(net), ret, Trit::S0);
	sampled_nets.push_back({net, ir::Net(ret[0])});
	return ir::Net(ret[0]);
}

ir::Value SvaGlobalClock::sampled(ir::Value value)
{
	ir::Value ret;
	for (int i = 0; i < (int)value.size(); i++)
		ret.append(sampled(ir::Net(value[i])));
	return ret;
}

ir::Value SvaGlobalClock::past(ir::Net tick, ir::Net gate, ir::Value value)
{
	ir::Value stored = netlist.add_placeholder_signal(value.size(), "$past");
	ir::Value next = netlist.Mux(stored, sampled(value), netlist.LogicAnd(tick, sampled(gate)));
	add_ff(next, stored, {});
	return next;
}

// Translates the AST of a property to the formulas of the engine
class PropertyTranslator {
public:
	SvaEngine engine;
	std::vector<ir::Net> atoms;

	// Set if the property has more than one clock
	SvaGlobalClock *const global;

	PropertyTranslator(ProceduralContext &procedural, slang::SourceRange range, bool default_strong,
					   SvaGlobalClock *global = nullptr)
		: global(global), procedural(procedural), netlist(procedural.netlist),
		  default_strong(default_strong), range(range), saved_global(procedural.eval.sva_global_clock),
		  saved_tick(procedural.eval.sva_tick)
	{
		procedural.eval.sva_global_clock = global;
	}

	~PropertyTranslator()
	{
		forget_locals(0);
		procedural.eval.sva_global_clock = saved_global;
		procedural.eval.sva_tick = saved_tick;
	}

	// The clock of a part of the property
	struct ClockScope {
		PropertyTranslator &translator;
		Prop saved_clock;
		ir::Net saved_tick;
		ClockScope(PropertyTranslator &translator, const ast::TimingControl &clocking)
			: translator(translator), saved_clock(translator.engine.clock),
			  saved_tick(translator.procedural.eval.sva_tick)
		{
			if (translator.global)
				translator.set_clock(clocking);
			else
				translator.check_clock(clocking);
		}
		~ClockScope()
		{
			translator.engine.clock = saved_clock;
			translator.procedural.eval.sva_tick = saved_tick;
		}
	};

	// Atom for the ticks of a clock (only with `global`)
	Prop clock_atom(const ast::TimingControl &clocking)
	{
		auto tick = global->tick(clocking);
		if (!tick)
			throw SvaAbort{};
		return raw_condition(*tick, true);
	}

	void set_clock(const ast::TimingControl &clocking)
	{
		engine.clock = clock_atom(clocking);
		procedural.eval.sva_tick = atoms.at(engine.atom_id(engine.clock));
	}

	// Clocks which the evaluation of the property starts with
	void leading_clocks(const ast::AssertionExpr &expr, Prop clock, std::set<Prop> &out)
	{
		switch (expr.kind) {
		case ast::AssertionExprKind::Simple:
			if (auto instance = get_instance(expr))
				return leading_clocks(instance_body(*instance), clock, out);
			break;
		case ast::AssertionExprKind::SequenceConcat: {
			auto &first = expr.as<ast::SequenceConcatExpr>().elements[0];
			if (first.delay.min == 0)
				leading_clocks(*first.sequence, clock, out);
			if (first.delay.max == 0u)
				return;
			break;
		}
		case ast::AssertionExprKind::SequenceWithMatch:
			return leading_clocks(expr.as<ast::SequenceWithMatchExpr>().expr, clock, out);
		case ast::AssertionExprKind::FirstMatch:
			return leading_clocks(expr.as<ast::FirstMatchAssertionExpr>().seq, clock, out);
		case ast::AssertionExprKind::StrongWeak:
			return leading_clocks(expr.as<ast::StrongWeakAssertionExpr>().expr, clock, out);
		case ast::AssertionExprKind::Abort:
			return leading_clocks(expr.as<ast::AbortAssertionExpr>().expr, clock, out);
		case ast::AssertionExprKind::Clocking: {
			auto &clocking = expr.as<ast::ClockingAssertionExpr>();
			return leading_clocks(clocking.expr, clock_atom(clocking.clocking), out);
		}
		case ast::AssertionExprKind::Unary: {
			auto &unary = expr.as<ast::UnaryAssertionExpr>();
			if (unary.op == ast::UnaryAssertionOperator::Not)
				return leading_clocks(unary.expr, clock, out);
			break;
		}
		case ast::AssertionExprKind::Binary: {
			using Op = ast::BinaryAssertionOperator;
			auto &binary = expr.as<ast::BinaryAssertionExpr>();
			switch (binary.op) {
			case Op::Until:
			case Op::SUntil:
			case Op::UntilWith:
			case Op::SUntilWith: break;
			case Op::OverlappedImplication:
			case Op::NonOverlappedImplication:
			case Op::OverlappedFollowedBy:
			case Op::NonOverlappedFollowedBy: return leading_clocks(binary.left, clock, out);
			default:
				leading_clocks(binary.left, clock, out);
				return leading_clocks(binary.right, clock, out);
			}
			break;
		}
		default: break;
		}
		out.insert(clock);
	}

	// Tick where the attempts start (only with `global`)
	ir::Net start(const ast::AssertionExpr &body)
	{
		std::set<Prop> clocks;
		leading_clocks(body, engine.clock, clocks);
		if (clocks.size() != 1)
			unsupported("property which starts with different clocks");
		return atoms.at(engine.atom_id(*clocks.begin()));
	}

	enum class Polarity { Positive, Negative, Unknown };
	bool allow_locals = false;

	Prop condition(const ast::Expression &expr)
	{
		if (global) {
			MethodFinder finder;
			expr.visit(finder);
			if (finder.found)
				return method_condition(expr);
		}
		return net_condition(netlist.ReduceBool(procedural.eval.sva(expr)));
	}

	// Finds calls of `triggered` and `matched`
	struct MethodFinder : public ast::ASTVisitor<MethodFinder, ast::VisitFlags::Expressions> {
		bool found = false;
		void handle(const ast::CallExpression &expr)
		{
			bool matched;
			if (get_sequence_method(expr, matched))
				found = true;
			else
				visitDefault(expr);
		}
	};

	// The state of the other sequence is known in the current step, unlike all
	// the other values, which are those of the step before
	Prop method_condition(const ast::Expression &expr)
	{
		bool matched;
		if (auto instance = get_sequence_method(expr, matched))
			return raw_condition(sequence_end(*instance, matched));
		if (expr.kind == ast::ExpressionKind::Conversion) {
			auto &operand = expr.as<ast::ConversionExpression>().operand();
			if (operand.type->getBitstreamWidth() == 1)
				return condition(operand);
		}
		if (expr.kind == ast::ExpressionKind::UnaryOp) {
			auto &unary = expr.as<ast::UnaryExpression>();
			if (unary.op == ast::UnaryOperator::LogicalNot)
				return engine.prop_not(condition(unary.operand()));
		}
		if (expr.kind == ast::ExpressionKind::BinaryOp) {
			auto &binary = expr.as<ast::BinaryExpression>();
			if (binary.op == ast::BinaryOperator::LogicalAnd)
				return engine.prop_and(condition(binary.left()), condition(binary.right()));
			if (binary.op == ast::BinaryOperator::LogicalOr)
				return engine.prop_or(condition(binary.left()), condition(binary.right()));
		}
		unsupported("'triggered' or 'matched' in an expression with other operators than !, && and ||");
	}

	ir::Net sequence_end(const ast::AssertionInstanceExpression &instance, bool matched);

	Prop net_condition(ir::Net net) { return raw_condition(global ? global->sampled(net) : net); }

	Prop raw_condition(ir::Net net, bool always_atom = false)
	{
		if (net == Trit::S0 && !always_atom)
			return SvaEngine::False;
		if (net == Trit::S1 && !always_atom)
			return SvaEngine::True;
		for (size_t i = 0; i < atoms.size(); i++)
			if (atoms[i] == net)
				return engine.atom((int)i);
		atoms.push_back(net);
		return engine.atom((int)atoms.size() - 1);
	}

	// Move a condition to the next tick if the property has more than one clock
	Prop at_tick(Prop cond) { return global ? engine.prop_at(engine.clock, cond) : cond; }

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
				return at_tick(condition(simple.expr));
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
			ClockScope scope(*this, clocking.clocking);
			return property(clocking.expr, polarity);
		}
		case ast::AssertionExprKind::Unary:
			return unary(expr.as<ast::UnaryAssertionExpr>(), polarity);
		case ast::AssertionExprKind::Binary:
			return binary(expr.as<ast::BinaryAssertionExpr>(), polarity);

		case ast::AssertionExprKind::Abort: {
			auto &abort = expr.as<ast::AbortAssertionExpr>();
			Prop cond = condition(abort.condition);
			if (global && abort.isSync)
				cond = engine.prop_and(engine.clock, cond);
			Prop body = property(abort.expr, polarity);
			return abort.action == ast::AbortAssertionExpr::Accept
				? engine.prop_accept_on(cond, body) : engine.prop_reject_on(cond, body);
		}
		case ast::AssertionExprKind::Conditional: {
			auto &conditional = expr.as<ast::ConditionalAssertionExpr>();
			Prop cond = at_tick(condition(conditional.condition));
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
				ret = if_else(at_tick(cond), property(*case_.items[i].body, polarity), ret);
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
				bool one_or_none = min == max && max <= 1;
				if (global && !one_or_none && (engine.first_clock(seq) != engine.clock ||
						(ret && engine.last_clock(*ret) != engine.clock)))
					unsupported("delay other than ##0 and ##1 between different clocks");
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
			ClockScope scope(*this, clocking.clocking);
			return sequence(clocking.expr);
		}
		case ast::AssertionExprKind::Binary: {
			auto &binary = expr.as<ast::BinaryAssertionExpr>();
			using Op = ast::BinaryAssertionOperator;
			NoAssignments guard(*this, true);
			if (binary.op == Op::Throughout) {
				const ast::AssertionExpr *left = &binary.left;
				while (auto instance = get_instance(*left))
					left = &instance_body(*instance);
				if (!ast::SimpleAssertionExpr::isKind(left->kind) ||
						left->as<ast::SimpleAssertionExpr>().repetition)
					unsupported("sequence on the left side of 'throughout'");
				Prop cond = condition(left->as<ast::SimpleAssertionExpr>().expr);
				Seq right = sequence(binary.right);
				require_single_clock(right);
				return engine.seq_throughout(cond, right);
			}
			Seq left = sequence(binary.left), right = sequence(binary.right);
			require_single_clock(left);
			require_single_clock(right);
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
			return non_vacuous_clocked(expr.as<ast::ClockingAssertionExpr>());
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

	Prop non_vacuous_clocked(const ast::ClockingAssertionExpr &expr)
	{
		ClockScope scope(*this, expr.clocking);
		return non_vacuous(expr.expr);
	}

	void require_single_clock(Seq seq)
	{
		if (global && engine.common_clock(seq) != engine.clock && engine.common_clock(seq) != SvaEngine::NoTick)
			unsupported("different clocks in the operands of a sequence operator other than ##0 and ##1");
	}

	void check_clock(const ast::TimingControl &clock_event)
	{
		auto &clocking = resolve_clock(clock_event);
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
	SvaGlobalClock *saved_global;
	ir::Net saved_tick;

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
		require_single_clock(seq);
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
		if (next_tick) {
			// With more than one clock this is just the next step, and what
			// follows waits for its own clock
			Prop clock = engine.clock;
			engine.clock = SvaEngine::NoClock;
			Seq step = engine.seq_condition(SvaEngine::True);
			engine.clock = clock;
			if (global && engine.seq_nullable(seq)) {
				// An empty match goes on at the first tick instead
				Seq tick = engine.seq_condition(SvaEngine::True);
				seq = engine.seq_or(engine.seq_concat(engine.seq_fusion(seq, tick), step), tick);
			} else {
				seq = engine.seq_concat(seq, step);
			}
		}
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
		if (global && (expr.op == Op::Until || expr.op == Op::SUntil || expr.op == Op::UntilWith ||
				expr.op == Op::SUntilWith)) {
			// Only the ticks count
			left = engine.prop_or(engine.prop_not(engine.clock), left);
			right = engine.prop_and(engine.clock, right);
		}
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
		// If set, this has to be the case again and again for a failure
		std::optional<ir::Net> repeated = {};
	};

	// Conditions for the attempts not to stay in a loop forever. If `universal`
	// is set then the conditions must not depend on any free choice.
	std::vector<Liveness> liveness(bool universal)
	{
		std::vector<Liveness> ret;
		std::vector<int> others, mixed;

		for (size_t i = 0; i < machine.states.size(); i++) {
			auto &state = machine.states[i];
			if (!state.must_leave)
				continue;
			if (!state.alternatives.empty()) {
				mixed.push_back((int)i);
				continue;
			}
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

		if (others.empty() && mixed.empty())
			return ret;
		if (universal)
			translator.unsupported("assumption of this property without a time limit");
		if (!mixed.empty())
			ret.push_back(follow_alternatives(mixed));
		if (!others.empty())
			ret.push_back(follow(others));
		return ret;
	}

private:
	Liveness follow(const std::vector<int> &others)
	{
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
		ir::Value next_value = to_value(next);
		add_registers(token, next_value);
		return finish_liveness(alive, netlist.ReduceBool(next_value));
	}

	// The same for loops with strong and weak operators. All the alternatives
	// of the chosen attempt are followed, and for each of them one obligation
	// which is going to fail. That is chosen by the solver too.
	Liveness follow_alternatives(const std::vector<int> &mixed)
	{
		int width = (int)machine.alternatives.size();
		ir::Value token = netlist.add_placeholder_signal(width, "sva_token");
		// The weak alternatives which are still to fail. Once all of them are
		// gone the next ones are those of that time, and so on. The attempt
		// fails if that goes on forever (this is the breakpoint construction for
		// co-Buechi automata).
		ir::Value open = netlist.add_placeholder_signal(width, "sva_weak");

		std::vector<ir::Net> here;
		for (int i = 0; i < width; i++)
			here.push_back(token[i]);
		ir::Net idle = netlist.LogicNot(netlist.ReduceBool(token));
		for (auto i : mixed) {
			ir::Net pick = netlist.LogicAnd(idle, netlist.LogicAnd(active[i], any_value()));
			idle = netlist.LogicAnd(idle, netlist.LogicNot(pick));
			for (auto id : machine.states[i].alternatives)
				here[id] = netlist.LogicOr(here[id], pick);
		}

		ir::Net alive = Trit::S0, holds = Trit::S0;
		std::vector<ir::Net> next(width, Trit::S0), next_open(width, Trit::S0);
		for (int i = 0; i < width; i++) {
			auto &alternative = machine.alternatives[i];
			alive = netlist.LogicOr(alive, here[i]);
			ir::Net undecided = netlist.LogicNot(condition(alternative.fail));
			size_t count = alternative.obligations.size();
			// Is there an obligation after this one?
			std::vector<ir::Net> later(count + 1, Trit::S0);
			for (size_t k = count; k-- > 0;)
				later[k] = netlist.LogicOr(later[k + 1], condition(alternative.obligations[k].condition));
			holds = netlist.LogicOr(holds, netlist.LogicAnd(here[i],
					netlist.LogicAnd(undecided, netlist.LogicNot(later[0]))));
			for (size_t k = 0; k < count; k++) {
				auto &obligation = alternative.obligations[k];
				ir::Net take = netlist.LogicAnd(undecided, condition(obligation.condition));
				if (k + 1 < count)
					take = netlist.LogicAnd(take, netlist.LogicOr(any_value(), netlist.LogicNot(later[k + 1])));
				undecided = netlist.LogicAnd(undecided, netlist.LogicNot(take));
				for (auto target : obligation.alternatives) {
					next[target] = netlist.LogicOr(next[target], netlist.LogicAnd(here[i], take));
					if (alternative.weak && machine.alternatives[target].weak)
						next_open[target] = netlist.LogicOr(next_open[target],
								netlist.LogicAnd(ir::Net(open[i]), take));
				}
			}
		}

		// The choice was wrong if one of the alternatives holds
		for (auto &net : next)
			net = netlist.LogicAnd(net, netlist.LogicNot(holds));
		for (auto &net : next_open)
			net = netlist.LogicAnd(net, netlist.LogicNot(holds));
		ir::Net all_failed = netlist.LogicNot(netlist.ReduceBool(to_value(next_open)));
		for (int i = 0; i < width; i++)
			if (machine.alternatives[i].weak)
				next_open[i] = netlist.LogicOr(next_open[i], netlist.LogicAnd(all_failed, next[i]));
		ir::Value next_value = to_value(next);
		add_registers(token, next_value);
		add_registers(open, to_value(next_open));

		Liveness ret = finish_liveness(alive, netlist.ReduceBool(next_value));
		ret.repeated = netlist.LogicAnd(procedural.timing.background_enable, all_failed);
		return ret;
	}

	static ir::Value to_value(const std::vector<ir::Net> &nets)
	{
		ir::Value ret;
		for (auto net : nets)
			ret.append(net);
		return ret;
	}

public:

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
		if (translator.global) {
			ir::Net enabled = netlist.LogicNot(disable);
			ir::Value next;
			for (int i = 0; i < (int)d.size(); i++)
				next.append(netlist.LogicAnd(ir::Net(d[i]), enabled));
			translator.global->add_ff(next, q, Trit::S0);
			return;
		}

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

// Is there a match of the sequence which ends in this step? For `matched` it
// may also have ended earlier, but after the previous tick of the clock.
ir::Net PropertyTranslator::sequence_end(const ast::AssertionInstanceExpression &instance, bool matched)
{
	PropertyTranslator translator(procedural, range, false, global);
	auto &engine = translator.engine;
	ir::Net tick = procedural.eval.sva_tick;
	engine.clock = translator.raw_condition(tick, true);
	auto &body = translator.instance_body(instance);
	ir::Net start = translator.start(body);
	Seq seq = translator.sequence(body);
	auto machine = engine.compile_matches(seq);
	MachineBuilder builder(translator, machine, procedural, start, Trit::S0);
	if (!matched)
		return builder.fail;

	ir::Value waiting = netlist.add_placeholder_signal(1, "sva_matched");
	global->add_ff(ir::Value(netlist.LogicOr(builder.fail,
			netlist.LogicAnd(ir::Net(waiting[0]), netlist.LogicNot(tick)))), waiting, Trit::S0);
	return ir::Net(waiting[0]);
}

// Process a 'concurrent assertion'
//
// The clock is part of the procedural context, or `clocking` if there is more
// than one.
static void process_property(const ast::ConcurrentAssertionStatement &statement,
							 const ast::StatementBlockSymbol *block,
							 ProceduralContext &procedural, const PropertyParts &parts,
							 const ast::Expression *default_disable,
							 SvaGlobalClock *global = nullptr,
							 const ast::TimingControl *clocking = nullptr)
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
		// Labels don't have to be unique, e.g. in unnamed blocks
		auto cell = netlist.backend->canvas->addCell(netlist.backend->canvas->uniquify(name), ID($check));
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

	PropertyTranslator translator(procedural, range, cover, global);
	auto &engine = translator.engine;

	try {
		// A cover statement is negated, see below. The constants for the local
		// variables would weaken an assumption.
		using Polarity = PropertyTranslator::Polarity;
		translator.allow_locals = flavor != "assume";
		if (global) {
			translator.set_clock(*clocking);
			start = translator.start(*parts.body);
		}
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

		// With more than one clock the condition is only of interest at the ticks
		if (!global && engine.is_condition(prop)) {
			MachineBuilder builder(translator, {}, procedural, start, disable);
			add_check(cell_name, flavor, builder.condition(prop));
			return;
		}

		if (has_registers && !global && (procedural.timing.kind != ProcessTiming::EdgeTriggered ||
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
		if (global && !liveness.empty() && flavor == "assert") {
			// The clocks don't stop
			for (auto tick : global->ticks())
				add_with_enable(netlist.backend->canvas->uniquify(cell_name + "_clock"), "fair", tick, Trit::S1);
		}
		for (auto &item : liveness) {
			if (item.repeated) {
				// The solver chooses if it looks for a failure of this property.
				// This way the condition has no influence on the other ones.
				ir::Net look = ir::Net(netlist.backend->canvas->Anyconst(
						netlist.backend->new_id("sva_look"), 1).as_bit());
				add_with_enable(netlist.backend->canvas->uniquify(cell_name + "_repeat"), "fair",
						netlist.LogicOr(*item.repeated, netlist.LogicNot(look)), Trit::S1);
				item.enable = netlist.LogicAnd(item.enable, look);
				item.reached = netlist.LogicOr(item.reached, netlist.LogicNot(look));
			}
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
		auto machine = engine.compile_matches(seq);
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

static void add_process(NetlistContext &netlist, const ast::ConcurrentAssertionStatement &statement,
						ProceduralContext &procedure)
{
	RTLIL::Process *rtlil_proc = netlist.backend->canvas->addProcess(netlist.backend->new_id());
	transfer_attrs(netlist, statement, rtlil_proc);
#ifndef SLANG_MUX_LOWERING
	procedure.copy_case_tree_into(rtlil_proc->root_case);
#endif
}

static bool same_clock(NetlistContext &netlist, const ast::TimingControl &a, const ast::TimingControl &b)
{
	if (&a == &b || a.isEquivalentTo(b))
		return true;
	auto x = a.as_if<ast::SignalEventControl>(), y = b.as_if<ast::SignalEventControl>();
	return x && y && x->edge == y->edge && !x->iffCondition && !y->iffCondition &&
		   netlist.eval(x->expr) == netlist.eval(y->expr);
}

// An input of a clocking block is sampled just before the clock event of this
// block, like the signals in an assertion.  So with the same clock, it is the
// signal itself.
static bool is_sampled_like_assertion(NetlistContext &netlist, const ast::ClockVarSymbol &var,
									  const ast::TimingControl *clocking)
{
	auto parent = var.getParentScope();
	if (!clocking || !parent || !ast::ClockingBlockSymbol::isKind(parent->asSymbol().kind))
		return false;
	auto &block = parent->asSymbol().as<ast::ClockingBlockSymbol>();
	auto skew = var.inputSkew.hasValue() ? var.inputSkew : block.getDefaultInputSkew();
	return var.direction == ast::ArgumentDirection::In && skew.edge == ast::EdgeKind::None &&
		   (!skew.delay || skew.delay->kind == ast::TimingControlKind::OneStepDelay) &&
		   same_clock(netlist, block.getEvent(), *clocking);
}

void process_freestanding_sva_property(NetlistContext &netlist,
									   const ast::ConcurrentAssertionStatement &statement,
									   const ast::StatementBlockSymbol *block,
									   const ast::Scope *scope)
{
	PropertyParts parts(statement.propertySpec);
	const ast::TimingControl *clocking = parts.clocking;

	ClockFinder finder;
	parts.body->visit(finder);
	if (!clocking && !finder.found.empty())
		clocking = finder.found.front();
	if (!clocking) {
		auto symbol = netlist.compilation.getDefaultClocking(scope ? *scope : netlist.realm);
		if (symbol && ast::ClockingBlockSymbol::isKind(symbol->kind))
			clocking = &symbol->as<ast::ClockingBlockSymbol>().getEvent();
	}

	// Properties with more than one clock, or with a clock which isn't just the
	// edge of a signal, are advanced with the global clock
	bool use_global_clock = finder.has_matched;
	if (clocking) {
		auto event = clocking->as_if<ast::SignalEventControl>();
		use_global_clock |= !event || (event->edge != ast::EdgeKind::PosEdge && event->edge != ast::EdgeKind::NegEdge);
		for (auto other : finder.found)
			use_global_clock |= !same_clock(netlist, *clocking, *other);
	}

	netlist.readable_clock_vars.clear();
	ClockFinder in_disable;
	if (parts.disable)
		parts.disable->visit(in_disable);
	if (auto disable = find_default_disable(netlist, scope))
		disable->visit(in_disable);
	// The condition of disable iff isn't sampled
	bool clock_vars_ok = clocking && in_disable.clock_vars.empty() && !use_global_clock;
	for (auto [expr, call_clock] : finder.clock_vars) {
		if (!clock_vars_ok || (call_clock && !same_clock(netlist, *clocking, *call_clock)) ||
				!is_sampled_like_assertion(netlist, expr->symbol.as<ast::ClockVarSymbol>(), clocking)) {
			netlist.add_diag(diag::ClockVarUnsupported, expr->sourceRange) << expr->symbol.name;
			return;
		}
	}
	for (auto &[expr, _] : finder.clock_vars)
		netlist.readable_clock_vars.insert(&expr->symbol);
	auto clear = std::unique_ptr<NetlistContext, void (*)(NetlistContext *)>(
			&netlist, [](NetlistContext *netlist) { netlist->readable_clock_vars.clear(); });

	if (clocking && use_global_clock) {
		SvaGlobalClock global(netlist);
		global.attribute_source = &statement;
		ProcessTiming implicit(ProcessTiming::Implicit);
		ProceduralContext procedure(netlist, implicit);
		process_property(statement, block, procedure, parts, find_default_disable(netlist, scope),
						 &global, clocking);
		add_process(netlist, statement, procedure);
		return;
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

	add_process(netlist, statement, procedure);
}

};
