//! Shared pre-ring DSP running on each provider's non-RT decoder thread before pushing
//! full-scale (`0 dBFS`, no master volume) interleaved stereo PCM into the SPSC ring.

use std::collections::VecDeque;
use std::f32::consts::PI;

/// Ceiling at -0.3 dBFS (10^(-0.3 / 20) ≈ 0.96605).
pub const LIMITER_CEILING: f32 = 0.966_050_9;

#[inline]
pub fn sanitize_sample(x: f32) -> f32 {
    if !x.is_finite() || x.abs() < 1e-24 {
        0.0
    } else {
        x.clamp(-1.0, 1.0)
    }
}

/// Converts a track's loudness relative to target (dB, positive = louder) into linear gain.
pub fn loudness_db_to_linear(loudness_db: Option<f32>, enabled: bool) -> f32 {
    if !enabled {
        return 1.0;
    }
    match loudness_db {
        Some(db) if db.is_finite() => {
            let clamped = (-db).clamp(-12.0, 6.0);
            10.0f32.powf(clamped / 20.0)
        }
        _ => 1.0,
    }
}

#[derive(Copy, Clone, Debug, Eq, PartialEq)]
pub enum EqPreset {
    Flat,
    BassBoost,
    Vocal,
    Treble,
}

impl EqPreset {
    pub fn from_str_name(s: &str) -> Self {
        match s.trim().to_ascii_lowercase().as_str() {
            "bass_boost" | "bass" => Self::BassBoost,
            "vocal" => Self::Vocal,
            "treble" => Self::Treble,
            _ => Self::Flat,
        }
    }

    pub fn as_str(self) -> &'static str {
        match self {
            Self::Flat => "flat",
            Self::BassBoost => "bass_boost",
            Self::Vocal => "vocal",
            Self::Treble => "treble",
        }
    }

    /// Returns `(low_db, mid_db, high_db)`.
    pub fn gains_db(self) -> (f32, f32, f32) {
        match self {
            Self::Flat => (0.0, 0.0, 0.0),
            Self::BassBoost => (4.5, -0.5, 0.5),
            Self::Vocal => (-1.5, 3.5, 1.0),
            Self::Treble => (0.0, 0.5, 4.0),
        }
    }
}

#[derive(Clone, Debug)]
struct Biquad {
    b0: f32,
    b1: f32,
    b2: f32,
    a1: f32,
    a2: f32,
    z1: [f32; 2],
    z2: [f32; 2],
}

impl Biquad {
    fn identity() -> Self {
        Self {
            b0: 1.0,
            b1: 0.0,
            b2: 0.0,
            a1: 0.0,
            a2: 0.0,
            z1: [0.0; 2],
            z2: [0.0; 2],
        }
    }

    fn peaking(sample_rate: f32, freq_hz: f32, q: f32, gain_db: f32) -> Self {
        if gain_db.abs() < 0.01 || sample_rate <= 0.0 {
            return Self::identity();
        }
        let a = 10.0f32.powf(gain_db / 40.0);
        let w0 = 2.0 * PI * (freq_hz.clamp(20.0, sample_rate * 0.45) / sample_rate);
        let cos_w0 = w0.cos();
        let alpha = w0.sin() / (2.0 * q.max(0.1));

        let b0 = 1.0 + alpha * a;
        let b1 = -2.0 * cos_w0;
        let b2 = 1.0 - alpha * a;
        let a0 = 1.0 + alpha / a;
        let a1 = -2.0 * cos_w0;
        let a2 = 1.0 - alpha / a;

        Self {
            b0: b0 / a0,
            b1: b1 / a0,
            b2: b2 / a0,
            a1: a1 / a0,
            a2: a2 / a0,
            z1: [0.0; 2],
            z2: [0.0; 2],
        }
    }

    fn reset(&mut self) {
        self.z1 = [0.0; 2];
        self.z2 = [0.0; 2];
    }

    #[inline]
    fn process(&mut self, ch: usize, x: f32) -> f32 {
        let y = self.b0 * x + self.z1[ch];
        self.z1[ch] = self.b1 * x - self.a1 * y + self.z2[ch];
        self.z2[ch] = self.b2 * x - self.a2 * y;
        y
    }
}

/// 3-band parametric stereo equalizer (100 Hz / 1 kHz / 8 kHz).
pub struct ParametricEq {
    sample_rate: u32,
    preset: EqPreset,
    bands: [Biquad; 3],
}

impl ParametricEq {
    pub fn new(sample_rate: u32, preset: EqPreset) -> Self {
        let mut eq = Self {
            sample_rate: sample_rate.max(8000),
            preset,
            bands: [Biquad::identity(), Biquad::identity(), Biquad::identity()],
        };
        eq.rebuild();
        eq
    }

    pub fn set_preset(&mut self, preset: EqPreset) {
        if self.preset != preset {
            self.preset = preset;
            self.rebuild();
        }
    }

    pub fn set_sample_rate(&mut self, sample_rate: u32) {
        let sr = sample_rate.max(8000);
        if self.sample_rate != sr {
            self.sample_rate = sr;
            self.rebuild();
        }
    }

    pub fn reset(&mut self) {
        for b in &mut self.bands {
            b.reset();
        }
    }

    fn rebuild(&mut self) {
        let sr = self.sample_rate as f32;
        let (low, mid, high) = self.preset.gains_db();
        self.bands[0] = Biquad::peaking(sr, 100.0, 0.707, low);
        self.bands[1] = Biquad::peaking(sr, 1000.0, 0.9, mid);
        self.bands[2] = Biquad::peaking(sr, 8000.0, 0.707, high);
    }

    #[inline]
    pub fn process_frame(&mut self, l: f32, r: f32) -> (f32, f32) {
        if self.preset == EqPreset::Flat {
            return (l, r);
        }
        let mut ol = l;
        let mut or = r;
        for b in &mut self.bands {
            ol = b.process(0, ol);
            or = b.process(1, or);
        }
        (ol, or)
    }
}

/// Lookahead brickwall peak limiter holding stereo peaks at `-0.3 dBFS`.
pub struct BrickwallLimiter {
    delay: Vec<f32>,
    cursor: usize,
    lookahead_frames: u64,
    frame_index: u64,
    peaks: VecDeque<(u64, f32)>,
    gain: f32,
    attack: f32,
    release: f32,
}

impl BrickwallLimiter {
    pub fn new(sample_rate: u32) -> Self {
        let sr = sample_rate.max(8000);
        let lookahead = ((sr as u64) * 2 / 1000).max(2);
        let attack = 1.0 - (-6.0 / (lookahead - 1) as f32).exp();
        let release = 1.0 - (-1000.0 / (100.0 * sr as f32)).exp();
        Self {
            delay: vec![0.0; (lookahead as usize) * 2],
            cursor: 0,
            lookahead_frames: lookahead,
            frame_index: 0,
            peaks: VecDeque::new(),
            gain: 1.0,
            attack,
            release,
        }
    }

    pub fn reset(&mut self) {
        self.delay.fill(0.0);
        self.cursor = 0;
        self.frame_index = 0;
        self.peaks.clear();
        self.gain = 1.0;
    }

    #[inline]
    pub fn process_frame(&mut self, l: f32, r: f32) -> (f32, f32) {
        let in_peak = l.abs().max(r.abs());
        while self.peaks.back().is_some_and(|&(_, p)| p <= in_peak) {
            self.peaks.pop_back();
        }
        self.peaks.push_back((self.frame_index, in_peak));
        while self
            .peaks
            .front()
            .is_some_and(|&(f, _)| f + self.lookahead_frames <= self.frame_index)
        {
            self.peaks.pop_front();
        }

        let out_l = std::mem::replace(&mut self.delay[self.cursor], l);
        let out_r = std::mem::replace(&mut self.delay[self.cursor + 1], r);
        self.cursor = (self.cursor + 2) % self.delay.len();
        self.frame_index += 1;

        let loudest = self.peaks.front().map_or(0.0, |&(_, p)| p);
        let target = if loudest > LIMITER_CEILING {
            LIMITER_CEILING / loudest
        } else {
            1.0
        };
        let coeff = if target < self.gain {
            self.attack
        } else {
            self.release
        };
        self.gain += (target - self.gain) * coeff;
        if target == 1.0 && (1.0 - self.gain).abs() < 1e-5 {
            self.gain = 1.0;
        }

        let gl = (out_l * self.gain).clamp(-LIMITER_CEILING, LIMITER_CEILING);
        let gr = (out_r * self.gain).clamp(-LIMITER_CEILING, LIMITER_CEILING);
        (sanitize_sample(gl), sanitize_sample(gr))
    }
}

/// Complete pre-ring DSP chain: Loudness Normalization -> Parametric EQ -> Brickwall Limiter.
pub struct DspChain {
    pub sample_rate: u32,
    pub normalize_enabled: bool,
    pub track_gain: f32,
    pub eq: ParametricEq,
    pub limiter: BrickwallLimiter,
}

impl DspChain {
    pub fn new(sample_rate: u32) -> Self {
        let sr = sample_rate.max(8000);
        Self {
            sample_rate: sr,
            normalize_enabled: true,
            track_gain: 1.0,
            eq: ParametricEq::new(sr, EqPreset::Flat),
            limiter: BrickwallLimiter::new(sr),
        }
    }

    pub fn set_sample_rate(&mut self, sample_rate: u32) {
        let sr = sample_rate.max(8000);
        if self.sample_rate != sr {
            self.sample_rate = sr;
            self.eq.set_sample_rate(sr);
            self.limiter = BrickwallLimiter::new(sr);
        }
    }

    pub fn set_track_loudness(&mut self, loudness_db: Option<f32>) {
        self.track_gain = loudness_db_to_linear(loudness_db, self.normalize_enabled);
    }

    pub fn reset(&mut self) {
        self.eq.reset();
        self.limiter.reset();
    }

    pub fn process_interleaved_in_place(&mut self, buf: &mut [f32]) {
        for frame in buf.chunks_exact_mut(2) {
            let l = if frame[0].is_finite() { frame[0] * self.track_gain } else { 0.0 };
            let r = if frame[1].is_finite() { frame[1] * self.track_gain } else { 0.0 };
            let (el, er) = self.eq.process_frame(l, r);
            let (ll, lr) = self.limiter.process_frame(el, er);
            frame[0] = ll;
            frame[1] = lr;
        }
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn test_limiter_clamps_peaks_to_minus_0_3_dbfs() {
        let mut chain = DspChain::new(48000);
        let mut pcm = vec![2.5f32; 512 * 2];
        chain.process_interleaved_in_place(&mut pcm);
        for &s in &pcm {
            assert!(s.is_finite());
            assert!(s.abs() <= LIMITER_CEILING + 1e-4, "peak exceeded ceiling: {s}");
        }
        assert!(pcm[pcm.len() - 1] > 0.8);
    }

    #[test]
    fn test_eq_bass_boost_increases_low_frequency_energy() {
        let mut flat = ParametricEq::new(48000, EqPreset::Flat);
        let mut boost = ParametricEq::new(48000, EqPreset::BassBoost);
        let mut energy_flat = 0.0f64;
        let mut energy_boost = 0.0f64;
        for i in 0..2048 {
            let x = (2.0 * PI * 100.0 * (i as f32) / 48000.0).sin() * 0.25;
            let (fl, _) = flat.process_frame(x, x);
            let (bl, _) = boost.process_frame(x, x);
            if i >= 512 {
                energy_flat += (fl as f64) * (fl as f64);
                energy_boost += (bl as f64) * (bl as f64);
            }
        }
        assert!(energy_boost > energy_flat * 1.5);
    }

    #[test]
    fn test_nan_and_inf_sanitized() {
        let mut chain = DspChain::new(48000);
        let mut pcm = vec![f32::NAN, f32::INFINITY, f32::NEG_INFINITY, 0.5];
        chain.process_interleaved_in_place(&mut pcm);
        for &s in &pcm {
            assert!(s.is_finite());
        }
    }
}
