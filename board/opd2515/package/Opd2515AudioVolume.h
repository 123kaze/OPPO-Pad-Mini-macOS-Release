// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026, UniXNU contributors. All rights reserved.
// Copyright (c) 2026, UniXNU-iceland contributors. All rights reserved.
//
// iceland audio (AUD2, 30 Nov 2026): the pure parts of IcelandAudio's stream ownership (A-1a) and of its volume control
// (A-1b, icesnd_volctl=1), kept apart from the IOKit code so the host test (build/runs/aud2/hosttest/t-audvol.cpp)
// builds this very file. The including file provides uint8_t .. uint64_t / int16_t .. int64_t.
//
// Provenance: UniXNU/UniXNU-sheng PR #162 (DinnerABC, head 39e883d294facf473695b498564985f9404bc62c, BSD-2-Clause-Patent,
// hardware-verified on 26C5035r there):
//   package/ShengAudioClient.h        each connection owns at most one reference per direction; the first reference's
//                                     start reaches the engine, only the last one's stop (or close) stops it; a stop from
//                                     a connection that owns none changes nothing
//   hal/ShengAudioVolume.h            the 16 macOS coarse steps -51.0 .. 0 dB (+2.5 / +3.0 / +3.5 / +4.0 dB groups), the
//                                     fine range -72 .. -51 dB below step 1, exact mute at zero; sheng_audio_hash and the
//                                     TPDF 16-bit quantizer
//   hal/ShengAudioPlugIn.c            DoIOOperation: the gain ramps linearly to a new value over 480 frames; the dither
//                                     seed is a per-frame hash (no shared PRNG state), left = hash(t), right = that ^ 0x9e3779b9;
//                                     silence stays exact zero
// Written here in integer form (sheng's runs in a user-space HAL plug-in in float; this runs in the kernel engine): the
// steps in eighths of a dB (every quarter step is a whole number of eighths), the gain in Q24 (sheng's volume_gain_q24),
// the dither as +-1 LSB TPDF in Q24 units, rounding half away from zero as sheng_audio_quantize. Our ring is already 16
// bit (the HAL converts), so at unity gain with no ramp the samples pass untouched (sheng dithers there: its source is
// float). The same engine-counting rule as Apple's IOAudioFamily (IOAudioEngine.cpp :1331-1361, APSL: the fact only: the
// engine stops when its last active user client stops).
#ifndef ICELAND_AUDIO_VOLUME_H
#define ICELAND_AUDIO_VOLUME_H

namespace iceaud {

// ---- A-1a: stream ownership ------------------------------------------------------------------------------------------------
struct Owners {
	uint32_t users;         // owners holding a reference (each StartIO'd connection once, kernel tests too)
};
// start: take `mine` (a no-op if held); the first owner's start runs doStart() (0 = started). stop: give `mine` back; only the
// last owner's runs doStop(). Returns 0 done, -1 refused (the start failed, or the count is full), 1 a stop that left the
// engine to the other owners, 2 a stop from an owner that held nothing (nothing changes).
template <class Start, class Stop>
inline int
own(Owners &o, bool &mine, bool start, Start doStart, Stop doStop)
{
	if (start) {
		if (mine) {
			return 0;
		}
		if (o.users == 0xffffffffu || (o.users == 0 && doStart() != 0)) {
			return -1;
		}
		o.users++;
		mine = true;
		return 0;
	}
	if (!mine) {
		return 2;
	}
	mine = false;
	if (o.users > 1) {
		o.users--;
		return 1;
	}
	o.users = 0;
	doStop();
	return 0;
}

// ---- A-1b: the volume curve -----------------------------------------------------------------------------------------------
enum : uint32_t {
	kVolRawMax = 64,                // the control's raw range 0..64: four raw steps per macOS key step (1/16 of the slider)
	kUnityQ24 = 1u << 24,
	kSlewFrames = 480,              // 10 ms at 48 kHz
};
// sheng #162's 17 step values, in eighths of a dB: -72 (step 0, the fine range's floor), -51, -48.5, -46, -43.5, -40.5,
// -37.5, -34.5, -31, -27.5, -24, -20, -16, -12, -8, -4, 0.
static const int16_t kStepDb8[17] = {
	-576, -408, -388, -368, -348, -324, -300, -276, -248, -220, -192, -160, -128, -96, -64, -32, 0,
};
// raw 0..64 to dB in eighths, linear between the steps (exact: every step's span is a multiple of four eighths)
inline int32_t
rawDb8(uint32_t raw)
{
	if (raw >= kVolRawMax) {
		return 0;
	}
	const uint32_t s = raw >> 2, q = raw & 3;
	return kStepDb8[s] + (kStepDb8[s + 1] - kStepDb8[s]) * int32_t(q) / 4;
}
// the gain of raw (Q24): 0 when muted or at raw 0 (exact mute), else 2^24 x 10^(dB / 20), by eighth-dB steps of
// 10^(-1/160) in Q31 on a Q32 accumulator (576 steps at most; the sound service's 21v way, hakios_iceland_adsp.c)
inline uint32_t
gainQ24(uint32_t raw, bool mute)
{
	if (mute || raw == 0) {
		return 0;
	}
	uint64_t g = 1ull << 32;
	for (int32_t k = rawDb8(raw); k < 0; k++) {
		g = (g * 2116800189ull + (1ull << 30)) >> 31;   // round(2^31 x 10^(-1/160))
	}
	return uint32_t((g + 128) >> 8);
}
inline uint32_t
hash(uint32_t x)        // sheng_audio_hash
{
	x ^= x >> 16;
	x *= 0x7feb352du;
	x ^= x >> 15;
	x *= 0x846ca68bu;
	return x ^ (x >> 16);
}
// one sample at gain g (Q24) with TPDF dither from seed (sheng_audio_quantize's form; silence and mute stay exact zero)
inline int16_t
scale(int32_t in, uint32_t g, uint32_t seed)
{
	if (in == 0 || g == 0) {
		return 0;
	}
	int64_t v = int64_t(in) * int64_t(g) + (int64_t(hash(seed) & 0xffff) - int64_t(hash(seed ^ 0xa3c59ac3u) & 0xffff)) * 256;
	v = v >= 0 ? (v + (1 << 23)) >> 24 : -((-v + (1 << 23)) >> 24);
	return int16_t(v > 32767 ? 32767 : v < -32768 ? -32768 : v);
}
struct Slew {
	uint32_t cur, target;   // Q24: the gain now, the one it moves to
	int32_t step;           // per frame while moving
	uint32_t left;          // frames still to move (0: steady)
};
inline void
slewReset(Slew &s, uint32_t g)
{
	s.cur = s.target = g;
	s.step = 0;
	s.left = 0;
}
// one stereo period in place at the gain `want`, reached over kSlewFrames frames from wherever the gain was; t = the
// engine's frame count at frame 0 (the dither seed). Unity and steady: nothing is touched.
inline void
apply(int16_t *f, uint32_t frames, Slew &s, uint32_t want, uint64_t t)
{
	if (want != s.target) {
		s.target = want;
		s.left = kSlewFrames;
		s.step = int32_t((int64_t(want) - int64_t(s.cur)) / int64_t(kSlewFrames));
	}
	if (s.left == 0 && s.cur == kUnityQ24) {
		return;
	}
	for (uint32_t i = 0; i < frames; i++, t++) {
		if (s.left != 0) {
			s.cur = --s.left == 0 ? s.target : uint32_t(int64_t(s.cur) + s.step);
		}
		const uint32_t seed = hash(uint32_t(t) ^ uint32_t(t >> 32));
		f[2 * i] = scale(f[2 * i], s.cur, seed);
		f[2 * i + 1] = scale(f[2 * i + 1], s.cur, seed ^ 0x9e3779b9u);
	}
}
}  // namespace iceaud

#endif /* ICELAND_AUDIO_VOLUME_H */
