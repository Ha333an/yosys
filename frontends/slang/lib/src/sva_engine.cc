//
// Yosys slang frontend
//
// Distributed under the terms of the ISC license, see LICENSE
//
#include "sva_engine.h"

#include <algorithm>
#include <functional>
#include <utility>

namespace slang_frontend {

SvaEngine::SvaEngine()
{
	add_prop({.kind = Kind::False});
	add_prop({.kind = Kind::True});
	never = add_seq({.kind = SeqKind::Never});
}

void SvaEngine::count_work()
{
	if (++work > max_work)
		throw Unsupported("property is too complex");
}

SvaEngine::Prop SvaEngine::add_prop(PropNode node)
{
	auto [it, inserted] = prop_ids.try_emplace(std::move(node), (Prop)props.size());
	if (inserted) {
		count_work();
		props.push_back(it->first);
	}
	return it->second;
}

int SvaEngine::join_clocks(int a, int b)
{
	if (a == b || b == NoTick)
		return a;
	return a == NoTick ? b : Mixed;
}

void SvaEngine::set_clocks(SeqNode &node) const
{
	auto join = [&](Seq a, Seq b) {
		node.first_clock = join_clocks(seqs[a].first_clock, seqs[b].first_clock);
		node.last_clock = join_clocks(seqs[a].last_clock, seqs[b].last_clock);
		node.common_clock = join_clocks(seqs[a].common_clock, seqs[b].common_clock);
	};
	switch (node.kind) {
	case SeqKind::Never:
	case SeqKind::Empty: break;
	case SeqKind::Condition:
		node.first_clock = node.last_clock = node.common_clock = node.b;
		break;
	case SeqKind::Concat:
		join(node.a, node.b);
		if (!seqs[node.a].nullable)
			node.first_clock = seqs[node.a].first_clock;
		if (!seqs[node.b].nullable)
			node.last_clock = seqs[node.b].last_clock;
		break;
	case SeqKind::Fusion:
		join(node.a, node.b);
		node.first_clock = seqs[node.a].first_clock;
		node.last_clock = seqs[node.b].last_clock;
		break;
	case SeqKind::Repeat:
	case SeqKind::FirstMatch: join(node.a, node.a); break;
	case SeqKind::And:
	case SeqKind::Intersect: join(node.a, node.b); break;
	case SeqKind::Or:
		for (auto arg : node.args) {
			node.first_clock = join_clocks(node.first_clock, seqs[arg].first_clock);
			node.last_clock = join_clocks(node.last_clock, seqs[arg].last_clock);
			node.common_clock = join_clocks(node.common_clock, seqs[arg].common_clock);
		}
		break;
	}
}

SvaEngine::Seq SvaEngine::add_seq(SeqNode node)
{
	set_clocks(node);
	auto [it, inserted] = seq_ids.try_emplace(std::move(node), (Seq)seqs.size());
	if (inserted) {
		count_work();
		seqs.push_back(it->first);
	}
	return it->second;
}

// ---- Conditions and formulas

SvaEngine::Prop SvaEngine::atom(int id)
{
	return add_prop({.kind = Kind::Atom, .a = id});
}

bool SvaEngine::is_condition(Prop p) const
{
	switch (props[p].kind) {
	case Kind::False:
	case Kind::True:
	case Kind::Atom:
	case Kind::NotAtom:
		return true;
	case Kind::And:
	case Kind::Or:
		return std::all_of(props[p].args.begin(), props[p].args.end(),
				[&](Prop arg) { return is_condition(arg); });
	default:
		return false;
	}
}

// Join alternatives which wait for the same sequence, and only differ in the
// number of ticks before it, i.e. `##[1:3] s` or `##[2:5] s` is `##[1:5] s`
void SvaEngine::merge_windows(std::set<Prop> &args)
{
	struct Window {
		uint32_t min, max;
		Prop prop;
	};
	std::map<std::tuple<Seq, Prop, int, int>, std::vector<Window>> groups;

	auto is_true = [&](Seq s) {
		return seqs[s].kind == SeqKind::Condition && seqs[s].a == True;
	};
	for (auto arg : args) {
		auto &node = props[arg];
		if (node.kind != Kind::Exists)
			continue;
		auto &seq = seqs[node.a];
		Window window{0, 0, arg};
		Seq rest = node.a;
		int gap_clock = seq.first_clock;
		if (seq.kind == SeqKind::Concat) {
			auto &gap = seqs[seq.a];
			if (is_true(seq.a)) {
				window.min = window.max = 1;
				gap_clock = gap.b;
				rest = seq.b;
			} else if (gap.kind == SeqKind::Repeat && is_true(gap.a)) {
				window.min = gap.min;
				window.max = gap.max;
				gap_clock = seqs[gap.a].b;
				rest = seq.b;
			}
		}
		groups[{rest, node.b, node.flags, gap_clock}].push_back(window);
	}

	for (auto &[key, windows] : groups) {
		auto [rest, prop, flags, gap_clock] = key;
		if (windows.size() < 2 || gap_clock < 0)
			continue;
		std::sort(windows.begin(), windows.end(), [](const Window &a, const Window &b) {
			return std::tie(a.min, a.max, a.prop) < std::tie(b.min, b.max, b.prop);
		});
		for (size_t i = 0; i < windows.size();) {
			uint32_t min = windows[i].min, max = windows[i].max;
			size_t end = i + 1;
			while (end < windows.size() && (max == Unbounded || windows[end].min <= max + 1)) {
				max = std::max(max, windows[end].max);
				end++;
			}
			if (end > i + 1) {
				for (size_t j = i; j < end; j++)
					args.erase(windows[j].prop);
				Prop saved = std::exchange(clock, gap_clock);
				Seq gap = seq_repeat(seq_condition(True), min, max);
				clock = saved;
				args.insert(prop_exists(seq_concat(gap, rest), prop, flags & 1));
			}
			i = end;
		}
	}
}

SvaEngine::Prop SvaEngine::make_nary(Kind kind, std::vector<Prop> args)
{
	const Prop neutral = (kind == Kind::And) ? True : False;
	const Prop absorbing = (kind == Kind::And) ? False : True;
	const Kind dual = (kind == Kind::And) ? Kind::Or : Kind::And;

	std::set<Prop> set;
	for (auto arg : args) {
		if (arg == absorbing)
			return absorbing;
		if (arg == neutral)
			continue;
		if (props[arg].kind == kind)
			set.insert(props[arg].args.begin(), props[arg].args.end());
		else
			set.insert(arg);
	}

	if (kind == Kind::Or && set.size() > 1)
		merge_windows(set);

	std::vector<Prop> result;
	for (auto arg : set) {
		auto &node = props[arg];
		if (node.kind == Kind::NotAtom) {
			auto it = prop_ids.find({.kind = Kind::Atom, .a = node.a});
			if (it != prop_ids.end() && set.count(it->second))
				return absorbing;
		}
		// Absorption: a && (a || b) is a, and a || (a && b) is a
		if (node.kind == dual && std::any_of(node.args.begin(), node.args.end(), [&](Prop sub) {
				return set.count(sub) != 0;
			}))
			continue;
		result.push_back(arg);
	}

	// Same with sets: (a && b) || (a && b && c) is a && b
	if (result.size() > 1 && result.size() < 64) {
		std::vector<Prop> kept;
		for (auto x : result) {
			auto &x_args = props[x].args;
			bool absorbed = props[x].kind == dual &&
					std::any_of(result.begin(), result.end(), [&](Prop y) {
						auto &y_args = props[y].args;
						return y != x && props[y].kind == dual && y_args.size() < x_args.size() &&
							   std::includes(
									   x_args.begin(), x_args.end(), y_args.begin(), y_args.end());
					});
			if (!absorbed)
				kept.push_back(x);
		}
		result.swap(kept);
	}

	if (result.empty())
		return neutral;
	if (result.size() == 1)
		return result[0];
	return add_prop({.kind = kind, .args = std::move(result)});
}

SvaEngine::Prop SvaEngine::prop_and(Prop a, Prop b) { return make_nary(Kind::And, {a, b}); }

SvaEngine::Prop SvaEngine::prop_or(Prop a, Prop b) { return make_nary(Kind::Or, {a, b}); }

SvaEngine::Prop SvaEngine::make_next(Prop p)
{
	if (p == True || p == False)
		return p;
	return add_prop({.kind = Kind::Next, .a = p});
}

SvaEngine::Prop SvaEngine::prop_exists(Seq s, Prop p, bool strong)
{
	if (s == never)
		return False;
	if (seqs[s].bounded())
		strong = true;
	return add_prop({.kind = Kind::Exists, .a = s, .b = p, .flags = strong ? 1 : 0});
}

SvaEngine::Prop SvaEngine::prop_forall(Seq s, Prop p)
{
	if (s == never)
		return True;
	return add_prop({.kind = Kind::Forall, .a = s, .b = p});
}

SvaEngine::Prop SvaEngine::prop_until(Prop a, Prop b, bool strong, bool with)
{
	return add_prop({.kind = Kind::Until, .a = a, .b = b, .flags = (strong ? 1 : 0) | (with ? 2 : 0)});
}

SvaEngine::Prop SvaEngine::prop_at(Prop clock, Prop p)
{
	if (props[clock].kind != Kind::Atom)
		throw std::logic_error("clock has to be an atom");
	clock_atoms.insert(props[clock].a);
	return add_prop({.kind = Kind::At, .a = clock, .b = p});
}

SvaEngine::Prop SvaEngine::make_abort(Kind kind, Prop condition, Prop p)
{
	if (p == True || p == False)
		return p;
	const PropNode node = props[p];
	if (node.kind == Kind::And || node.kind == Kind::Or) {
		// Each part is aborted on its own
		std::vector<Prop> args;
		for (auto arg : node.args)
			args.push_back(make_abort(kind, condition, arg));
		return make_nary(node.kind, std::move(args));
	}
	return add_prop({.kind = kind, .a = condition, .b = p});
}

SvaEngine::Prop SvaEngine::prop_accept_on(Prop condition, Prop p)
{
	return add_prop({.kind = Kind::AcceptOn, .a = condition, .b = p});
}

SvaEngine::Prop SvaEngine::prop_reject_on(Prop condition, Prop p)
{
	return add_prop({.kind = Kind::RejectOn, .a = condition, .b = p});
}

SvaEngine::Prop SvaEngine::prop_not(Prop p)
{
	auto found = negations.find(p);
	if (found != negations.end())
		return found->second;

	const PropNode node = props[p];
	Prop ret;
	switch (node.kind) {
	case Kind::False: ret = True; break;
	case Kind::True: ret = False; break;
	case Kind::Atom: ret = add_prop({.kind = Kind::NotAtom, .a = node.a}); break;
	case Kind::NotAtom: ret = atom(node.a); break;
	case Kind::And:
	case Kind::Or: {
		std::vector<Prop> args;
		for (auto arg : node.args)
			args.push_back(prop_not(arg));
		ret = make_nary(node.kind == Kind::And ? Kind::Or : Kind::And, std::move(args));
		break;
	}
	case Kind::Next: ret = make_next(prop_not(node.a)); break;
	case Kind::Exists:
		if (!(node.flags & 1))
			negated_weak_sequence = true;
		ret = prop_forall(node.a, prop_not(node.b));
		break;
	case Kind::Forall: ret = prop_exists(node.a, prop_not(node.b), true); break;
	case Kind::Until:
		ret = prop_until(prop_not(node.b), prop_not(node.a), !(node.flags & 1), !(node.flags & 2));
		break;
	case Kind::AcceptOn: ret = prop_reject_on(node.a, prop_not(node.b)); break;
	case Kind::RejectOn: ret = prop_accept_on(node.a, prop_not(node.b)); break;
	case Kind::At: ret = prop_at(node.a, prop_not(node.b)); break;
	default: throw std::logic_error("unreachable");
	}

	negations[p] = ret;
	return ret;
}

// ---- Sequences

// Arithmetic on lengths, `Unbounded` stays as it is
static uint32_t add_length(uint32_t a, uint32_t b)
{
	return (uint32_t)std::min<uint64_t>((uint64_t)a + b, SvaEngine::Unbounded);
}

static uint32_t multiply_length(uint32_t a, uint32_t b)
{
	return (uint32_t)std::min<uint64_t>((uint64_t)a * b, SvaEngine::Unbounded);
}

SvaEngine::Seq SvaEngine::seq_condition(Prop condition)
{
	if (!is_condition(condition))
		throw std::logic_error("condition expected");
	// `False` isn't the same as `never`: the attempt has to fail at the tick of
	// the condition, as it could be aborted before
	//
	// All the lengths are in ticks, no matter how long it takes
	if (clock != NoClock)
		clock_atoms.insert(props[clock].a);
	return add_seq({.kind = SeqKind::Condition,
			.a = condition,
			.b = clock,
			.min_length = 1,
			.max_length = 1});
}

SvaEngine::Seq SvaEngine::seq_empty() { return add_seq({.kind = SeqKind::Empty, .nullable = true}); }

SvaEngine::Seq SvaEngine::seq_concat(Seq a, Seq b)
{
	if (a == never || b == never)
		return never;
	if (seqs[a].kind == SeqKind::Empty)
		return b;
	if (seqs[b].kind == SeqKind::Empty)
		return a;
	if (seqs[a].kind == SeqKind::Concat)
		// Keep the lists on the right, so that equal sequences have equal nodes
		return seq_concat(seqs[a].a, seq_concat(seqs[a].b, b));
	return add_seq({.kind = SeqKind::Concat,
			.a = a,
			.b = b,
			.nullable = seqs[a].nullable && seqs[b].nullable,
			.min_length = add_length(seqs[a].min_length, seqs[b].min_length),
			.max_length = add_length(seqs[a].max_length, seqs[b].max_length)});
}

SvaEngine::Seq SvaEngine::seq_fusion(Seq a, Seq b)
{
	if (a == never || b == never || seqs[a].kind == SeqKind::Empty ||
			seqs[b].kind == SeqKind::Empty)
		return never;
	// Empty matches don't count, so both sides have one tick or more
	uint32_t min = std::max(seqs[a].min_length, 1u) + (std::max(seqs[b].min_length, 1u) - 1);
	uint32_t max = Unbounded;
	if (seqs[a].bounded() && seqs[b].bounded())
		max = add_length(seqs[a].max_length, seqs[b].max_length - 1);
	return add_seq({.kind = SeqKind::Fusion, .a = a, .b = b, .min_length = min, .max_length = max});
}

SvaEngine::Seq SvaEngine::seq_repeat(Seq a, uint32_t min, uint32_t max)
{
	if (max == 0)
		return seq_empty();
	if (min == 1 && max == 1)
		return a;
	if (a == never)
		return min == 0 ? seq_empty() : never;
	if (seqs[a].kind == SeqKind::Empty)
		return a;
	if (seqs[a].nullable)
		// Empty iterations are always possible
		min = 0;
	return add_seq({.kind = SeqKind::Repeat,
			.a = a,
			.min = min,
			.max = max,
			.nullable = min == 0,
			.min_length = multiply_length(min, seqs[a].min_length),
			.max_length = multiply_length(max, seqs[a].max_length)});
}

SvaEngine::Seq SvaEngine::seq_delay(Seq a, uint32_t min, uint32_t max, Seq b)
{
	if (min == 0) {
		Seq fusion = seq_fusion(a, b);
		if (max == 0)
			return fusion;
		return make_seq_or({fusion, seq_delay(a, 1, max, b)});
	}
	Seq gap = seq_repeat(seq_condition(True), min - 1, max == Unbounded ? Unbounded : max - 1);
	return seq_concat(a, seq_concat(gap, b));
}

SvaEngine::Seq SvaEngine::seq_goto(Prop condition, uint32_t min, uint32_t max)
{
	Seq wait = seq_repeat(seq_condition(prop_not(condition)), 0, Unbounded);
	return seq_repeat(seq_concat(wait, seq_condition(condition)), min, max);
}

SvaEngine::Seq SvaEngine::seq_nonconsecutive(Prop condition, uint32_t min, uint32_t max)
{
	Seq wait = seq_repeat(seq_condition(prop_not(condition)), 0, Unbounded);
	return seq_concat(seq_goto(condition, min, max), wait);
}

SvaEngine::Seq SvaEngine::make_seq_or(std::vector<Seq> args)
{
	std::set<Seq> set;
	for (auto arg : args) {
		if (arg == never)
			continue;
		if (seqs[arg].kind == SeqKind::Or)
			set.insert(seqs[arg].args.begin(), seqs[arg].args.end());
		else
			set.insert(arg);
	}
	if (set.empty())
		return never;
	if (set.size() == 1)
		return *set.begin();
	SeqNode node{.kind = SeqKind::Or, .args = std::vector<Seq>(set.begin(), set.end())};
	node.min_length = Unbounded;
	for (auto arg : set) {
		node.nullable |= seqs[arg].nullable;
		node.min_length = std::min(node.min_length, seqs[arg].min_length);
		node.max_length = std::max(node.max_length, seqs[arg].max_length);
	}
	return add_seq(std::move(node));
}

SvaEngine::Seq SvaEngine::seq_or(Seq a, Seq b) { return make_seq_or({a, b}); }

SvaEngine::Seq SvaEngine::seq_and(Seq a, Seq b)
{
	if (a == never || b == never)
		return never;
	if (a > b)
		std::swap(a, b);
	return add_seq({.kind = SeqKind::And,
			.a = a,
			.b = b,
			.nullable = seqs[a].nullable && seqs[b].nullable,
			.min_length = std::max(seqs[a].min_length, seqs[b].min_length),
			.max_length = std::max(seqs[a].max_length, seqs[b].max_length)});
}

SvaEngine::Seq SvaEngine::seq_intersect(Seq a, Seq b)
{
	if (a == never || b == never)
		return never;
	if (a == b)
		return a;
	uint32_t min = std::max(seqs[a].min_length, seqs[b].min_length);
	uint32_t max = std::min(seqs[a].max_length, seqs[b].max_length);
	if (min > max)
		return never;
	if (a > b)
		std::swap(a, b);
	return add_seq({.kind = SeqKind::Intersect,
			.a = a,
			.b = b,
			.nullable = seqs[a].nullable && seqs[b].nullable,
			.min_length = min,
			.max_length = max});
}

SvaEngine::Seq SvaEngine::seq_throughout(Prop condition, Seq b)
{
	return seq_intersect(seq_repeat(seq_condition(condition), 0, Unbounded), b);
}

SvaEngine::Seq SvaEngine::seq_within(Seq a, Seq b)
{
	Seq any = seq_repeat(seq_condition(True), 0, Unbounded);
	return seq_intersect(seq_concat(any, seq_concat(a, any)), b);
}

SvaEngine::Seq SvaEngine::seq_first_match(Seq a)
{
	if (a == never || seqs[a].kind == SeqKind::Condition || seqs[a].kind == SeqKind::FirstMatch)
		return a;
	if (seqs[a].nullable)
		// The empty match is the first one
		return seq_empty();
	return add_seq({.kind = SeqKind::FirstMatch,
			.a = a,
			.min_length = seqs[a].min_length,
			.max_length = seqs[a].max_length});
}

void SvaEngine::merge_steps(std::vector<Step> &steps)
{
	std::map<Seq, std::vector<Prop>> conditions;
	for (auto &step : steps)
		if (step.rest != never)
			conditions[step.rest].push_back(step.condition);
	steps.clear();
	for (auto &[rest, list] : conditions) {
		Prop condition = make_nary(Kind::Or, list);
		if (condition != False)
			steps.push_back({condition, rest});
	}
}

const std::vector<SvaEngine::Step> &SvaEngine::linear_form(Seq s)
{
	auto it = linear_forms.find(s);
	if (it == linear_forms.end()) {
		auto steps = compute_linear_form(s);
		Prop clock = seqs[s].first_clock;
		if (clock > 0 && !seqs[s].nullable) {
			// Nothing changes before the tick everything is waiting for
			std::vector<Step> at_tick;
			for (auto &step : steps) {
				Prop condition = cofactor(step.condition, props[clock].a, true);
				at_tick.push_back({prop_and(clock, condition), step.rest});
			}
			at_tick.push_back({prop_not(clock), s});
			steps.swap(at_tick);
		}
		merge_steps(steps);
		it = linear_forms.emplace(s, std::move(steps)).first;
	}
	return it->second;
}

std::vector<SvaEngine::Step> SvaEngine::compute_linear_form(Seq s)
{
	count_work();
	const SeqNode node = seqs[s];
	std::vector<Step> ret;

	switch (node.kind) {
	case SeqKind::Never:
	case SeqKind::Empty:
		break;

	case SeqKind::Condition:
		if (node.b == NoClock) {
			ret.push_back({node.a, End});
		} else {
			ret.push_back({prop_and(node.b, node.a), End});
			ret.push_back({prop_not(node.b), s});
		}
		break;

	case SeqKind::Concat:
		for (auto step : std::vector<Step>(linear_form(node.a))) {
			if (step.rest == End) {
				ret.push_back({step.condition, node.b});
				if (seqs[node.b].nullable)
					ret.push_back({step.condition, End});
			} else {
				ret.push_back({step.condition, seq_concat(step.rest, node.b)});
				// step.rest may be nullable only if it can also end here,
				// which has its own step
			}
		}
		if (seqs[node.a].nullable)
			for (auto step : std::vector<Step>(linear_form(node.b)))
				ret.push_back(step);
		break;

	case SeqKind::Fusion:
		for (auto step : std::vector<Step>(linear_form(node.a))) {
			if (step.rest == End) {
				for (auto step2 : std::vector<Step>(linear_form(node.b)))
					ret.push_back({prop_and(step.condition, step2.condition), step2.rest});
			} else {
				ret.push_back({step.condition, seq_fusion(step.rest, node.b)});
			}
		}
		break;

	case SeqKind::Repeat: {
		Seq rest = seq_repeat(node.a, node.min > 0 ? node.min - 1 : 0,
				node.max == Unbounded ? Unbounded : node.max - 1);
		for (auto step : std::vector<Step>(linear_form(node.a))) {
			if (step.rest == End) {
				if (seqs[rest].kind != SeqKind::Empty)
					ret.push_back({step.condition, rest});
				if (seqs[rest].nullable)
					ret.push_back({step.condition, End});
			} else {
				ret.push_back({step.condition, seq_concat(step.rest, rest)});
			}
		}
		break;
	}

	case SeqKind::Or:
		for (auto arg : node.args)
			for (auto step : std::vector<Step>(linear_form(arg)))
				ret.push_back(step);
		break;

	case SeqKind::And:
	case SeqKind::Intersect: {
		bool same_length = node.kind == SeqKind::Intersect;
		std::vector<Step> left = linear_form(node.a), right = linear_form(node.b);
		for (auto &l : left)
			for (auto &r : right) {
				Prop condition = prop_and(l.condition, r.condition);
				if (l.rest == End && r.rest == End)
					ret.push_back({condition, End});
				else if (l.rest != End && r.rest != End)
					ret.push_back({condition, same_length ? seq_intersect(l.rest, r.rest)
														  : seq_and(l.rest, r.rest)});
				else if (!same_length)
					ret.push_back({condition, l.rest == End ? r.rest : l.rest});
			}
		if (!same_length) {
			// An empty match of one side leaves the other one
			if (seqs[node.a].nullable)
				ret.insert(ret.end(), right.begin(), right.end());
			if (seqs[node.b].nullable)
				ret.insert(ret.end(), left.begin(), left.end());
		}
		break;
	}

	case SeqKind::FirstMatch: {
		// The alternatives have to be followed together, as the end of one
		// of them ends the other ones too
		Prop end = False;
		std::vector<Step> others;
		for (auto step : std::vector<Step>(linear_form(node.a))) {
			if (step.rest == End)
				end = prop_or(end, step.condition);
			else
				others.push_back(step);
		}
		ret.push_back({end, End});

		std::vector<Seq> chosen;
		std::function<void(size_t, Prop)> choose = [&](size_t i, Prop condition) {
			count_work();
			if (condition == False)
				return;
			if (i == others.size()) {
				if (!chosen.empty())
					ret.push_back({condition, seq_first_match(make_seq_or(chosen))});
				return;
			}
			chosen.push_back(others[i].rest);
			choose(i + 1, prop_and(condition, others[i].condition));
			chosen.pop_back();
			choose(i + 1, prop_and(condition, prop_not(others[i].condition)));
		};
		choose(0, prop_not(end));
		break;
	}
	}

	return ret;
}

// ---- Advancing properties

// Replace each `Next(q)` with `Next(abort(q))`
SvaEngine::Prop SvaEngine::abort_next(Kind kind, Prop condition, Prop p)
{
	const PropNode node = props[p];
	switch (node.kind) {
	case Kind::Next:
		return make_next(make_abort(kind, condition, node.a));
	case Kind::And:
	case Kind::Or: {
		std::vector<Prop> args;
		for (auto arg : node.args)
			args.push_back(abort_next(kind, condition, arg));
		return make_nary(node.kind, std::move(args));
	}
	default:
		return p;
	}
}

// Rewrite a property to a formula made of atoms, `And`, `Or` and `Next` only
SvaEngine::Prop SvaEngine::expand(Prop p)
{
	auto found = expansions.find(p);
	if (found != expansions.end())
		return found->second;

	count_work();
	const PropNode node = props[p];
	Prop ret;
	switch (node.kind) {
	case Kind::And:
	case Kind::Or: {
		std::vector<Prop> args;
		for (auto arg : node.args)
			args.push_back(expand(arg));
		ret = make_nary(node.kind, std::move(args));
		break;
	}
	case Kind::Exists: {
		std::vector<Prop> args;
		for (auto step : std::vector<Step>(linear_form(node.a))) {
			if (step.rest == End)
				args.push_back(prop_and(step.condition, expand(node.b)));
			else
				args.push_back(prop_and(step.condition,
						make_next(prop_exists(step.rest, node.b, node.flags & 1))));
		}
		ret = make_nary(Kind::Or, std::move(args));
		break;
	}
	case Kind::Forall: {
		std::vector<Prop> args;
		for (auto step : std::vector<Step>(linear_form(node.a))) {
			Prop condition = prop_not(step.condition);
			if (step.rest == End)
				args.push_back(prop_or(condition, expand(node.b)));
			else
				args.push_back(prop_or(condition, make_next(prop_forall(step.rest, node.b))));
		}
		ret = make_nary(Kind::And, std::move(args));
		break;
	}
	case Kind::Until: {
		Prop a = expand(node.a), b = expand(node.b);
		if (node.flags & 2)
			ret = prop_and(a, prop_or(b, make_next(p)));
		else
			ret = prop_or(b, prop_and(a, make_next(p)));
		break;
	}
	case Kind::At:
		ret = prop_and(prop_or(prop_not(node.a), expand(node.b)), prop_or(node.a, make_next(p)));
		break;
	case Kind::AcceptOn:
		ret = prop_or(node.a, abort_next(node.kind, node.a, expand(node.b)));
		break;
	case Kind::RejectOn:
		ret = prop_and(prop_not(node.a), abort_next(node.kind, node.a, expand(node.b)));
		break;
	default:
		ret = p;
		break;
	}

	expansions[p] = ret;
	return ret;
}

SvaEngine::Prop SvaEngine::cofactor(Prop p, int atom, bool value)
{
	const Kind kind = props[p].kind;
	if (kind == Kind::Atom || kind == Kind::NotAtom) {
		if (props[p].a != atom)
			return p;
		return ((kind == Kind::Atom) == value) ? True : False;
	}
	if (kind != Kind::And && kind != Kind::Or)
		return p;

	auto key = std::make_tuple(p, atom, value);
	auto found = cofactors.find(key);
	if (found != cofactors.end())
		return found->second;

	count_work();
	std::vector<Prop> args;
	for (auto arg : std::vector<Prop>(props[p].args))
		args.push_back(cofactor(arg, atom, value));
	Prop ret = make_nary(kind, std::move(args));
	cofactors[key] = ret;
	return ret;
}

std::optional<int> SvaEngine::find_atom(Prop p) const
{
	auto &node = props[p];
	if (node.kind == Kind::Atom || node.kind == Kind::NotAtom)
		return node.a;
	if (node.kind == Kind::And || node.kind == Kind::Or)
		for (auto arg : node.args)
			if (auto ret = find_atom(arg))
				return ret;
	return {};
}

SvaEngine::Prop SvaEngine::strip_next(Prop p)
{
	const PropNode node = props[p];
	if (node.kind == Kind::Next)
		return node.a;
	if (node.kind != Kind::And && node.kind != Kind::Or)
		return p;
	std::vector<Prop> args;
	for (auto arg : node.args)
		args.push_back(strip_next(arg));
	return make_nary(node.kind, std::move(args));
}

// Move `And` to the top, as each of its arguments can be a state of its own.
// It also limits the number of different formulas which can be reached.
SvaEngine::Prop SvaEngine::to_clauses(Prop p)
{
	const PropNode node = props[p];
	if (node.kind != Kind::And && node.kind != Kind::Or)
		return p;
	auto found = clauses.find(p);
	if (found != clauses.end())
		return found->second;

	count_work();
	std::vector<Prop> args;
	for (auto arg : node.args)
		args.push_back(to_clauses(arg));

	Prop ret;
	if (node.kind == Kind::And) {
		ret = make_nary(Kind::And, std::move(args));
	} else {
		ret = False;
		for (auto arg : args) {
			auto parts = [&](Prop q) {
				return props[q].kind == Kind::And ? props[q].args : std::vector<Prop>{q};
			};
			std::vector<Prop> left = parts(ret), right = parts(arg), product;
			if (left.size() * right.size() > max_clauses) {
				ret = p;
				break;
			}
			for (auto l : left)
				for (auto r : right)
					product.push_back(prop_or(l, r));
			ret = make_nary(Kind::And, std::move(product));
		}
	}
	clauses[p] = ret;
	return ret;
}

void SvaEngine::split(Prop p, std::vector<Prop> &out)
{
	p = to_clauses(p);
	if (p == True)
		return;
	if (props[p].kind == Kind::And)
		out.insert(out.end(), props[p].args.begin(), props[p].args.end());
	else
		out.push_back(p);
}

// Find out for which conditions `p` fails at this tick, and what has to hold
// from the next tick on
void SvaEngine::transitions(Prop p, Prop condition, Prop &fail, std::map<Prop, Prop> &next)
{
	count_work();
	if (p == True || condition == False)
		return;
	if (p == False) {
		fail = prop_or(fail, condition);
		return;
	}

	const PropNode node = props[p];
	if (node.kind == Kind::And) {
		// The arguments are independent obligations. An attempt which fails
		// in this tick due to a plain condition doesn't need to go on.
		for (auto arg : node.args)
			if (is_condition(arg)) {
				fail = prop_or(fail, prop_and(condition, prop_not(arg)));
				condition = prop_and(condition, arg);
			}
		for (auto arg : node.args)
			if (!is_condition(arg))
				transitions(arg, condition, fail, next);
		return;
	}

	auto atom = find_atom(p);
	if (!atom) {
		std::vector<Prop> targets;
		split(strip_next(p), targets);
		for (auto target : targets) {
			auto it = next.try_emplace(target, False).first;
			it->second = prop_or(it->second, condition);
		}
		return;
	}

	if (node.kind == Kind::Or) {
		// Nothing is left to do if one of the conditions holds
		Prop rest = p;
		for (auto arg : node.args) {
			Kind kind = props[arg].kind;
			if (kind == Kind::Atom || kind == Kind::NotAtom) {
				condition = prop_and(condition, prop_not(arg));
				rest = cofactor(rest, props[arg].a, kind == Kind::NotAtom);
			}
		}
		if (rest != p) {
			transitions(rest, condition, fail, next);
			return;
		}
	}

	Prop positive = this->atom(*atom);
	transitions(cofactor(p, *atom, true), prop_and(condition, positive), fail, next);
	transitions(cofactor(p, *atom, false), prop_and(condition, prop_not(positive)), fail, next);
}

// What an attempt is waiting for in the state `p`. If `top` is set then the
// property is the whole state, i.e. the obligations of `Forall` after a match
// become independent states.
int SvaEngine::pending(Prop p, bool top) const
{
	auto &node = props[p];
	int ret = 0;
	switch (node.kind) {
	case Kind::And:
	case Kind::Or:
		for (auto arg : node.args)
			ret |= pending(arg, false);
		break;
	case Kind::Next: ret = pending(node.a, top); break;
	case Kind::Exists:
		if (!seqs[node.a].bounded())
			ret = (node.flags & 1) ? PendingStrong : PendingWeak;
		ret |= pending(node.b, false);
		break;
	case Kind::Forall:
		if (!seqs[node.a].bounded())
			ret = PendingWeak;
		if (!top)
			ret |= pending(node.b, false);
		break;
	case Kind::Until:
		ret = (node.flags & 1) ? PendingStrong : PendingWeak;
		if (!top)
			ret |= pending(node.a, false);
		ret |= pending(node.b, false);
		break;
	case Kind::At: ret = pending(node.b, false); break;
	case Kind::AcceptOn:
	case Kind::RejectOn: ret = pending(node.b, top); break;
	default: break;
	}
	return ret;
}

// The edge is only taken while there is no tick of some clock. An attempt can't
// go on like that forever.
bool SvaEngine::is_wait(const Edge &edge, int state)
{
	return edge.target == state &&
		   std::any_of(clock_atoms.begin(), clock_atoms.end(),
				   [&](int atom) { return cofactor(edge.condition, atom, true) == False; });
}

// Can an attempt stay in `p` forever without failing?
bool SvaEngine::is_weak(Prop p) const
{
	auto &node = props[p];
	switch (node.kind) {
	case Kind::Exists: return !seqs[node.a].bounded() && !(node.flags & 1);
	case Kind::Forall: return !seqs[node.a].bounded();
	case Kind::Until: return !(node.flags & 1);
	case Kind::AcceptOn:
	case Kind::RejectOn: return is_weak(node.b);
	default: return false;
	}
}

// Prepare the state for a loop with weak and strong operators
void SvaEngine::add_alternatives(Machine &machine, State &state, Prop clause, std::map<Prop, int> &ids)
{
	const char *message = "too complex combination of strong and weak operators";
	std::vector<std::pair<Prop, int>> todo;

	auto get_list = [&](Prop clause) {
		std::vector<int> ret;
		auto list = props[clause].kind == Kind::Or ? props[clause].args : std::vector<Prop>{clause};
		for (auto p : list) {
			// `to_clauses` has given up
			if (props[p].kind == Kind::And || props[p].kind == Kind::Or)
				throw Unsupported(message);
			auto [it, inserted] = ids.try_emplace(p, (int)ids.size());
			if (inserted)
				todo.push_back({p, it->second});
			ret.push_back(it->second);
		}
		return ret;
	};

	state.alternatives = get_list(clause);
	while (!todo.empty()) {
		auto [p, id] = todo.back();
		todo.pop_back();
		if (id >= 1000)
			throw Unsupported(message);
		Alternative ret{.weak = is_weak(p), .fail = False};
		std::map<Prop, Prop> next;
		transitions(expand(p), True, ret.fail, next);
		for (auto [target, condition] : next)
			ret.obligations.push_back({condition, get_list(target)});
		if ((int)machine.alternatives.size() <= id)
			machine.alternatives.resize(id + 1);
		machine.alternatives[id] = std::move(ret);
	}
}

bool SvaEngine::Machine::has_liveness() const
{
	return std::any_of(states.begin(), states.end(), [](auto &state) { return state.must_leave; });
}

SvaEngine::Machine SvaEngine::compile_matches(Seq s)
{
	// An additional atom at the end of the matches. It is false for the failures
	// and true for the edges, so that the attempts go on after a match.
	const int end = std::numeric_limits<int>::max();
	Machine machine = compile(prop_forall(s, atom(end)), true);
	for (auto &state : machine.states) {
		state.fail = cofactor(state.fail, end, false);
		for (auto &edge : state.edges)
			edge.condition = cofactor(edge.condition, end, true);
		state.edges.erase(std::remove_if(state.edges.begin(), state.edges.end(),
								  [](const Edge &edge) { return edge.condition == False; }),
				state.edges.end());
	}
	return machine;
}

SvaEngine::Machine SvaEngine::compile(Prop p, bool safety_only)
{
	Machine machine;
	std::vector<Prop> state_props;
	std::unordered_map<Prop, int> state_ids;

	auto get_state = [&](Prop q) {
		auto [it, inserted] = state_ids.try_emplace(q, (int)state_props.size());
		if (inserted) {
			if (state_props.size() >= max_states)
				throw Unsupported("property needs too many states");
			state_props.push_back(q);
		}
		return it->second;
	};

	std::vector<Prop> initial;
	split(p, initial);
	for (auto q : initial)
		machine.initial.push_back(get_state(q));

	for (size_t i = 0; i < state_props.size(); i++) {
		State state{.fail = False, .edges = {}, .must_leave = false, .loop_size = 0};
		std::map<Prop, Prop> next;
		transitions(expand(state_props[i]), True, state.fail, next);
		for (auto [target, condition] : next)
			state.edges.push_back({condition, get_state(target)});
		machine.states.push_back(std::move(state));
	}

	if (safety_only)
		return machine;

	// Find the loops (strongly connected components, Tarjan without recursion)
	int count = (int)machine.states.size();
	std::vector<int> index(count, -1), low(count, 0), stack;
	std::vector<bool> on_stack(count, false);
	int counter = 0;
	std::map<Prop, int> alternative_ids;
	for (int root = 0; root < count; root++) {
		if (index[root] >= 0)
			continue;
		std::vector<std::pair<int, size_t>> calls{{root, 0}};
		while (!calls.empty()) {
			auto &[v, edge] = calls.back();
			if (edge == 0) {
				index[v] = low[v] = counter++;
				stack.push_back(v);
				on_stack[v] = true;
			}
			if (edge < machine.states[v].edges.size()) {
				int w = machine.states[v].edges[edge++].target;
				if (index[w] < 0)
					calls.push_back({w, 0});
				else if (on_stack[w])
					low[v] = std::min(low[v], index[w]);
				continue;
			}
			int done = v;
			if (low[done] == index[done]) {
				std::vector<int> component;
				int w;
				do {
					w = stack.back();
					stack.pop_back();
					on_stack[w] = false;
					component.push_back(w);
				} while (w != done);

				bool loop = component.size() > 1 ||
						std::any_of(machine.states[done].edges.begin(),
								machine.states[done].edges.end(),
								[&](const Edge &e) { return e.target == done && !is_wait(e, done); });
				if (loop) {
					int flags = 0;
					for (auto u : component)
						machine.states[u].loop_size = (int)component.size();
					for (auto u : component)
						flags |= pending(state_props[u], true);
					if (flags == (PendingStrong | PendingWeak))
						for (auto u : component)
							add_alternatives(machine, machine.states[u], state_props[u], alternative_ids);
					if (flags & PendingStrong)
						for (auto u : component)
							machine.states[u].must_leave = true;
				}
			}
			calls.pop_back();
			if (!calls.empty())
				low[calls.back().first] = std::min(low[calls.back().first], low[done]);
		}
	}

	return machine;
}

// ---- Debugging

std::string SvaEngine::seq_text(Seq s) const
{
	auto &node = seqs[s];
	auto range = [&] {
		return std::to_string(node.min) + ":" +
			   (node.max == Unbounded ? std::string("$") : std::to_string(node.max));
	};
	switch (node.kind) {
	case SeqKind::Never: return "never";
	case SeqKind::Empty: return "empty";
	case SeqKind::Condition: return (node.b ? "@" + text(node.b) + " " : "") + text(node.a);
	case SeqKind::Concat: return "(" + seq_text(node.a) + " ##1 " + seq_text(node.b) + ")";
	case SeqKind::Fusion: return "(" + seq_text(node.a) + " ##0 " + seq_text(node.b) + ")";
	case SeqKind::Repeat: return seq_text(node.a) + "[*" + range() + "]";
	case SeqKind::And: return "(" + seq_text(node.a) + " and " + seq_text(node.b) + ")";
	case SeqKind::Intersect:
		return "(" + seq_text(node.a) + " intersect " + seq_text(node.b) + ")";
	case SeqKind::FirstMatch: return "first_match(" + seq_text(node.a) + ")";
	case SeqKind::Or: {
		std::string ret;
		for (auto arg : node.args)
			ret += (ret.empty() ? "(" : " or ") + seq_text(arg);
		return ret + ")";
	}
	}
	return "?";
}

std::string SvaEngine::text(Prop p) const
{
	auto &node = props[p];
	switch (node.kind) {
	case Kind::False: return "0";
	case Kind::True: return "1";
	case Kind::Atom: return "a" + std::to_string(node.a);
	case Kind::NotAtom: return "!a" + std::to_string(node.a);
	case Kind::And:
	case Kind::Or: {
		std::string ret;
		for (auto arg : node.args)
			ret += (ret.empty() ? "(" : (node.kind == Kind::And ? " && " : " || ")) + text(arg);
		return ret + ")";
	}
	case Kind::Next: return "next " + text(node.a);
	case Kind::Exists:
		return std::string((node.flags & 1) ? "strong(" : "weak(") + seq_text(node.a) + " #-# " +
			   text(node.b) + ")";
	case Kind::Forall: return "(" + seq_text(node.a) + " |-> " + text(node.b) + ")";
	case Kind::Until:
		return "(" + text(node.a) + ((node.flags & 1) ? " s_until" : " until") +
			   ((node.flags & 2) ? "_with " : " ") + text(node.b) + ")";
	case Kind::At: return "at(" + text(node.a) + ") " + text(node.b);
	case Kind::AcceptOn: return "accept_on(" + text(node.a) + ") " + text(node.b);
	case Kind::RejectOn: return "reject_on(" + text(node.a) + ") " + text(node.b);
	}
	return "?";
}

}; // namespace slang_frontend
