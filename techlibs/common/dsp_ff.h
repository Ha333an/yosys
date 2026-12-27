// ISC License
//
// Copyright (C) 2024 Microchip Technology Inc. and its subsidiaries
//
// Permission to use, copy, modify, and/or distribute this software for any
// purpose with or without fee is hereby granted, provided that the above
// copyright notice and this permission notice appear in all copies.
//
// THE SOFTWARE IS PROVIDED "AS IS" AND THE AUTHOR DISCLAIMS ALL WARRANTIES
// WITH REGARD TO THIS SOFTWARE INCLUDING ALL IMPLIED WARRANTIES OF
// MERCHANTABILITY AND FITNESS. IN NO EVENT SHALL THE AUTHOR BE LIABLE FOR
// ANY SPECIAL, DIRECT, INDIRECT, OR CONSEQUENTIAL DAMAGES OR ANY DAMAGES
// WHATSOEVER RESULTING FROM LOSS OF USE, DATA OR PROFITS, WHETHER IN AN
// ACTION OF CONTRACT, NEGLIGENCE OR OTHER TORTIOUS ACTION, ARISING OUT OF
// OR IN CONNECTION WITH THE USE OR PERFORMANCE OF THIS SOFTWARE.

#ifndef DSP_FF_H
#define DSP_FF_H

#include "kernel/matcher.h"
#include "kernel/ff.h"
#include "kernel/ffinit.h"

YOSYS_NAMESPACE_BEGIN

// Helper function to remove unused bits
inline SigSpec dsp_unextend(const SigSpec &sig)
{
	int i = {};
	for (i = GetSize(sig)-1; i > 0; i--)
		if (sig[i] != sig[i-1])
			break;
	// Do not remove non-const sign bit
	if (sig[i].wire)
		++i;
	return sig.extract(0, i);
}

// Number of low bits of P that have users besides the DSP
inline int dsp_used_width(const MatchPatternBase &pm, const SigSpec &P)
{
	int i = {};
	for (i = GetSize(P)-1; i >= 0; i--)
		if (pm.nusers(P[i]) > 1)
			break;
	i++;
	log_assert(pm.nusers(P.extract_end(i)) <= 1);
	return i;
}

inline bool dsp_same_ff_controls(const MatchPatternBase &pm, Cell *ff, Cell *other)
{
	if (ff->type != other->type)
		return false;
	if (ff->type.in(ID($sdff), ID($sdffe), ID($sdffce))) {
		if (pm.param(ff, ID::SRST_POLARITY) != pm.param(other, ID::SRST_POLARITY))
			return false;
		if (pm.port(ff, ID::SRST) != pm.port(other, ID::SRST))
			return false;
	}
	if (ff->type.in(ID($dffe), ID($sdffe), ID($sdffce))) {
		if (pm.param(ff, ID::EN_POLARITY) != pm.param(other, ID::EN_POLARITY))
			return false;
		if (pm.port(ff, ID::EN) != pm.port(other, ID::EN))
			return false;
	}
	return true;
}

inline bool dsp_is_extension_of(const SigSpec &sig, const SigSpec &low)
{
	SigSpec high = sig.extract_end(GetSize(low));
	return high == SigSpec(low[GetSize(low)-1], GetSize(high)) || high == SigSpec(State::S0, GetSize(high));
}

// Smallest and largest value of a signal
inline std::pair<int64_t, int64_t> dsp_value_range(const SigSpec &sig, bool is_signed)
{
	int size = GetSize(sig);
	if (is_signed)
		while (size > 1 && sig[size-1] == sig[size-2])
			size--;
	int64_t low = 0, high = 0;
	for (int i = 0; i < size; i++) {
		if (sig[i] == State::S0)
			continue;
		int64_t weight = int64_t(1) << i;
		if (is_signed && i == size-1)
			weight = -weight;
		if (weight < 0 || sig[i] == State::S1)
			low += weight;
		if (weight > 0 || sig[i] == State::S1)
			high += weight;
	}
	return {low, high};
}

// The post-adder in a DSP adds the complete product.  Check that this is the
// same as the operand of the adder: its lowest `width' bits are bits of the
// product, and the others must be the bits that the product has there.
inline bool dsp_adds_product(const MatchPatternBase &pm, Cell *add, IdString port, int width,
		std::pair<int64_t, int64_t> a, std::pair<int64_t, int64_t> b)
{
	SigSpec operand = pm.port(add, port);
	operand.extend_u0(GetSize(pm.port(add, ID::Y)), pm.param(add, ID::A_SIGNED).as_bool() && pm.param(add, ID::B_SIGNED).as_bool());
	if (width >= GetSize(operand))
		return true;
	SigSpec rest = operand.extract_end(width);
	int64_t low = std::min({a.first * b.first, a.first * b.second, a.second * b.first, a.second * b.second});
	int64_t high = std::max({a.first * b.first, a.first * b.second, a.second * b.first, a.second * b.second});
	if (rest.is_fully_zero() && low >= 0 && high < int64_t(1) << width)
		return true;
	return rest == SigSpec(operand[width-1], GetSize(rest)) &&
			low >= -(int64_t(1) << (width-1)) && high < int64_t(1) << (width-1);
}

// The pre-adder has `width' bits: check that a narrower sum does not overflow
inline bool dsp_preadder_fits(const MatchPatternBase &pm, Cell *cell, const SigSpec &sig, int width)
{
	auto range = [](int size, bool is_signed) -> std::pair<int64_t, int64_t> {
		if (size == 0)
			return {0, 0};
		if (is_signed)
			return {-(int64_t(1) << (size-1)), (int64_t(1) << (size-1)) - 1};
		return {0, (int64_t(1) << size) - 1};
	};

	bool is_signed = pm.param(cell, ID::A_SIGNED).as_bool();
	if (pm.param(cell, ID::B_SIGNED).as_bool() != is_signed)
		return false;
	auto [a_low, a_high] = range(GetSize(pm.port(cell, ID::A)), is_signed);
	auto [b_low, b_high] = range(GetSize(pm.port(cell, ID::B)), is_signed);
	int64_t low = a_low + (cell->type == ID($add) ? b_low : -b_high);
	int64_t high = a_high + (cell->type == ID($add) ? b_high : -b_low);

	int y_size = GetSize(pm.port(cell, ID::Y));
	if (y_size >= width)
		return true;
	bool y_signed = sig[y_size] == sig[y_size-1];
	if (!y_signed && sig[y_size] != State::S0)
		return false;
	auto [y_low, y_high] = range(y_size, y_signed);
	return low >= y_low && high <= y_high;
}

struct DspFf
{
	Cell *cell = nullptr;
	SigSpec sig = {};
	SigBit clock = {};
};

// Store each bit only once in a register.  A sign-extended result repeats its
// sign bit; the registers in the DSP provide this bit once, and the other bits
// would be left without a driver.
inline void dsp_drop_repeated_ff_bits(Module *module, const pool<IdString> &dsp_types)
{
	bool has_dsp = false;
	for (auto cell : module->cells())
		if (dsp_types.count(cell->type))
			has_dsp = true;
	if (!has_dsp)
		return;

	SigMap sigmap(module);
	FfInitVals initvals(&sigmap, module);

	bool changed = false;
	for (auto cell : module->selected_cells()) {
		if (!cell->type.in(ID($dff), ID($dffe), ID($sdff), ID($sdffe)) || cell->get_bool_attribute(ID::keep))
			continue;
		FfData ff(&initvals, cell);
		dict<std::pair<SigBit, std::pair<State, State>>, SigBit> stored;
		std::vector<int> bits;
		SigSig copies;
		for (int i = 0; i < ff.width; i++) {
			SigBit d = sigmap(ff.sig_d[i]), q = ff.sig_q[i];
			State srst = ff.has_srst ? ff.val_srst[i] : State::Sx;
			auto key = std::make_pair(d, std::make_pair(ff.val_init[i], srst));
			auto it = stored.find(key);
			if (it == stored.end() || !d.wire || !q.wire || q.wire->get_bool_attribute(ID::keep)) {
				stored[key] = q;
				bits.push_back(i);
			} else {
				copies.first.append(q);
				copies.second.append(it->second);
			}
		}
		if (copies.first.empty())
			continue;
		FfData rest = ff.slice(bits);
		ff.remove();
		rest.emit();
		module->connect(copies);
		changed = true;
	}
	if (!changed)
		return;

	// The passes replace the output of a register by its input in the ports
	// of a DSP: use one name for each bit
	sigmap.set(module);
	for (auto cell : module->cells())
		if (dsp_types.count(cell->type) || cell->type.in(ID($add), ID($sub), ID($mux)))
			for (auto port : {ID::A, ID::B, ID::C, ID::D})
				if (cell->hasPort(port))
					cell->setPort(port, sigmap(cell->getPort(port)));
}

struct DspFfIndex
{
	struct FfSlice {
		Cell *cell = nullptr;
		int offset = {};
	};

	MatchIndex<SigBit, FfSlice> by_q = {};
	MatchIndex<SigBit, FfSlice> by_d = {};

	void add_input(const MatchPatternBase &pm, Cell *cell)
	{
		// async reset flops are only taken when in_dffe allows them
		// does not support clock inversion
		if (cell->type.in(ID($dff), ID($dffe), ID($sdff), ID($sdffe), ID($adff), ID($adffe)) && pm.param(cell, ID::CLK_POLARITY).as_bool()) {
			// it is possible that only part of a dff output matches argQ
			for (int offset = 0; offset < GetSize(pm.port(cell, ID::D)); offset++)
				by_q.add(pm.port(cell, ID::Q)[offset], {cell, offset});
		}
	}

	void add_output(const MatchPatternBase &pm, Cell *cell)
	{
		// does not support clock inversion
		if (cell->type.in(ID($dff), ID($dffe), ID($sdff), ID($sdffe)) && pm.param(cell, ID::CLK_POLARITY).as_bool())
			for (int offset = 0; offset < GetSize(pm.port(cell, ID::D)); offset++)
				by_d.add(pm.port(cell, ID::D)[offset], {cell, offset});
	}

	static bool nonzero_init(const SigChunk &c)
	{
		Const init = c.wire->attributes.at(ID::init, Const());
		if (!init.empty())
			for (auto b : init.extract(c.offset, c.width))
				if (b != State::Sx && b != State::S0)
					return true;
		return false;
	}

	// Subpattern for matching against input registers, based on knowledge of the
	//   'Q' input.
	DspFf in_dffe(const MatchPatternBase &pm, const SigSpec &argQ, SigBit clock, bool allow_async = false) const
	{
		DspFf found = {};
		if (argQ.empty())
			return found;
		for (const auto &c : argQ.chunks()) {
			// Abandon matches when 'Q' is a constant
			if (!c.wire)
				return found;
			// Abandon matches when 'Q' has the keep attribute set
			if (c.wire->attributes.get_bool(ID::keep))
				return found;
			// Abandon matches when 'Q' has a non-zero init attribute set
			// (not supported by the DSP)
			if (nonzero_init(c))
				return found;
		}
		for (auto &[ff, offset] : pm.candidates(by_q.find(argQ[0]))) {
			// only consider async rst flops when flag is set
			if (ff->type.in(ID($adff), ID($adffe)) && !allow_async)
				continue;
			// Check that reset value, if present, is fully 0.
			bool noResetFlop = ff->type.in(ID($dff), ID($dffe));
			bool srstZero = ff->type.in(ID($sdff), ID($sdffe)) && pm.param(ff, ID::SRST_VALUE).is_fully_zero();
			bool arstZero = ff->type.in(ID($adff), ID($adffe)) && pm.param(ff, ID::ARST_VALUE).is_fully_zero();
			if (!noResetFlop && !srstZero && !arstZero)
				continue;
			// Check that the rest of argQ is present
			if (GetSize(pm.port(ff, ID::Q)) < offset + GetSize(argQ))
				continue;
			if (pm.port(ff, ID::Q).extract(offset, GetSize(argQ)) != argQ)
				continue;
			// clock must be consistent
			if (clock != SigBit() && pm.port(ff, ID::CLK)[0] != clock)
				continue;
			SigSpec Q = pm.port(ff, ID::Q);
			found.cell = ff;
			found.clock = pm.port(ff, ID::CLK);
			found.sig = argQ;
			SigSpec D = pm.port(ff, ID::D);
			found.sig.replace(Q, D);
		}
		return found;
	}

	// Subpattern for matching against output registers, based on knowledge of the
	//   'D' input.
	// At a high level:
	//   (1) Starting from an optional $mux cell that implements clock enable
	//       semantics --- one where the given 'D' argument (partially or fully)
	//       drives one of its two inputs
	//   (2) Starting from, or continuing onto, another optional $mux cell that
	//       implements synchronous reset semantics --- one where the given 'D'
	//       argument (or the clock enable $mux output) drives one of its two inputs
	//       and where the other input is fully zero
	//   (3) Match for a $dff cell (whose 'D' input is the 'D' argument, or the
	//       output of the previous clock enable or reset $mux cells)
	DspFf out_dffe(const MatchPatternBase &pm, const SigSpec &argD, SigBit clock) const
	{
		DspFf found = {};
		for (auto c : argD.chunks())
			// Abandon matches when 'D' has the keep attribute set
			if (c.wire->attributes.get_bool(ID::keep))
				return found;
		for (auto &[ff, offset] : pm.candidates(by_d.find(argD[0]))) {
			// Check that the rest of argD is present
			if (GetSize(pm.port(ff, ID::D)) < offset + GetSize(argD))
				continue;
			if (pm.port(ff, ID::D).extract(offset, GetSize(argD)) != argD)
				continue;
			// The other bits of the register must not store bits of argD as well,
			// since only the registered value is available later
			SigSpec other = pm.port(ff, ID::D);
			other.remove(offset, GetSize(argD));
			if (!other.extract(argD).empty())
				continue;
			// Check that reset value, if present, is fully 0.
			if (ff->type.in(ID($sdff), ID($sdffe)) && !pm.param(ff, ID::SRST_VALUE).extract(offset, GetSize(argD)).is_fully_zero())
				continue;
			if (clock != SigBit() && pm.port(ff, ID::CLK)[0] != clock)
				continue;
			SigSpec D = pm.port(ff, ID::D);
			SigSpec Q = pm.port(ff, ID::Q);
			SigSpec argQ = argD;
			argQ.replace(D, Q);

			// Abandon matches when 'Q' has a non-zero init attribute set
			// (not supported by the DSP)
			bool init_ok = true;
			for (auto c : argQ.chunks())
				if (nonzero_init(c)) {
					init_ok = false;
					break;
				}
			if (!init_ok)
				continue;

			found.cell = ff;
			found.sig = argQ;
			found.clock = pm.port(ff, ID::CLK);
		}
		return found;
	}

	// Take an input register for a DSP register slot: on a match, record the
	// flop in n.*ff and move n.*sig and n.clock to its input side. With
	// same_controls set, the flop must share its enable and reset with it.
	template <typename Match>
	bool absorb_in(const MatchPatternBase &pm, Match &n, Cell *Match::*ff, SigSpec Match::*sig, Cell *same_controls = nullptr, bool allow_async = false) const
	{
		DspFf found = in_dffe(pm, n.*sig, n.clock, allow_async);
		if (!found.cell || (same_controls && !dsp_same_ff_controls(pm, found.cell, same_controls)))
			return false;
		n.*ff = found.cell;
		n.clock = found.clock;
		n.*sig = found.sig;
		return true;
	}

	template <typename Match>
	bool absorb_in_async(const MatchPatternBase &pm, Match &n, Cell *Match::*ff, SigSpec Match::*sig) const
	{
		return absorb_in(pm, n, ff, sig, nullptr, true);
	}

	template <typename Match>
	bool absorb_out(const MatchPatternBase &pm, Match &n, Cell *Match::*ff, SigSpec Match::*sig) const
	{
		DspFf found = out_dffe(pm, n.*sig, n.clock);
		if (!found.cell)
			return false;
		n.*ff = found.cell;
		n.clock = found.clock;
		n.*sig = found.sig;
		return true;
	}
};

YOSYS_NAMESPACE_END

#endif
