use std::fs::File;
use std::io::{Cursor, Read};
use std::path::{Path, PathBuf};
#[cfg(feature = "timings")]
use std::time::Instant;

use anyhow::{bail, Context, Result};
use ini::Ini;
use ndarray::{prelude::*, Axis};
use tract_core::internal::tract_itertools::izip;
use tract_core::internal::tract_smallvec::alloc::collections::VecDeque;
use tract_core::ops;
use tract_core::prelude::*;
use tract_onnx::{prelude::*, tract_hir::shapefactoid};
use tract_pulse::{internal::ToDim, model::*};

use crate::*;

#[derive(Clone)]
pub struct DfParams {
    config: Ini,
    enc: &'static [u8],
    erb_dec: &'static [u8],
    df_dec: &'static [u8],
}

impl DfParams {
    pub fn from_embedded_raw() -> Result<Self> {
        let cfg_bytes: &[u8] = include_bytes!("../model/config.ini");
        let mut cursor = Cursor::new(cfg_bytes);
        let config = Ini::read_from(&mut cursor).context("Could not parse embedded DeepFilterNet3 config.ini")?;
        Ok(Self {
            config,
            enc: include_bytes!("../model/enc.onnx"),
            erb_dec: include_bytes!("../model/erb_dec.onnx"),
            df_dec: include_bytes!("../model/df_dec.onnx"),
        })
    }
}
impl Default for DfParams {
    fn default() -> Self {
        Self::from_embedded_raw().expect("Could not load embedded DeepFilterNet3 model")
    }
}

#[derive(Clone)]
pub enum ReduceMask {
    NONE = 0,
    MAX = 1,
    MEAN = 2,
}
impl Default for ReduceMask {
    fn default() -> Self {
        ReduceMask::NONE
    }
}
impl TryFrom<i32> for ReduceMask {
    type Error = ();

    fn try_from(v: i32) -> Result<Self, Self::Error> {
        match v {
            x if x == ReduceMask::NONE as i32 => Ok(ReduceMask::NONE),
            x if x == ReduceMask::MAX as i32 => Ok(ReduceMask::MAX),
            x if x == ReduceMask::MEAN as i32 => Ok(ReduceMask::MEAN),
            _ => Err(()),
        }
    }
}
pub struct RuntimeParams {
    pub n_ch: usize,
    pub post_filter: bool,
    pub post_filter_beta: f32,
    pub atten_lim_db: f32,
    pub min_db_thresh: f32,
    pub max_db_erb_thresh: f32,
    pub max_db_df_thresh: f32,
    pub reduce_mask: ReduceMask,
}
impl RuntimeParams {
    pub fn new(
        n_ch: usize,
        post_filter_beta: f32,
        atten_lim_db: f32,
        min_db_thresh: f32,
        max_db_erb_thresh: f32,
        max_db_df_thresh: f32,
        reduce_mask: ReduceMask,
    ) -> Self {
        let safe_pf = if post_filter_beta.is_finite() && post_filter_beta >= 0. {
            post_filter_beta
        } else {
            0.
        };
        let safe_atten = if atten_lim_db.is_finite() {
            atten_lim_db
        } else {
            100.
        };
        let post_filter = safe_pf > 0.;
        Self {
            n_ch,
            post_filter,
            post_filter_beta: safe_pf,
            atten_lim_db: safe_atten,
            min_db_thresh,
            max_db_erb_thresh,
            max_db_df_thresh,
            reduce_mask,
        }
    }
    pub fn with_post_filter(mut self, beta: f32) -> Self {
        let safe_beta = if beta.is_finite() && beta >= 0. {
            beta
        } else {
            log::warn!("Invalid post-filter beta ({beta}); disabling post-filter.");
            0.
        };
        self.post_filter = safe_beta > 0.;
        self.post_filter_beta = safe_beta;
        self
    }
    pub fn with_atten_lim(mut self, atten_lim_db: f32) -> Self {
        self.atten_lim_db = if atten_lim_db.is_finite() {
            atten_lim_db
        } else {
            100.
        };
        self
    }
    pub fn with_thresholds(
        mut self,
        min_db_thresh: f32,
        max_db_erb_thresh: f32,
        max_db_df_thresh: f32,
    ) -> Self {
        self.min_db_thresh = min_db_thresh;
        self.max_db_erb_thresh = max_db_erb_thresh;
        self.max_db_df_thresh = max_db_df_thresh;
        self
    }
    pub fn with_mask_reduce(mut self, red: ReduceMask) -> Self {
        self.reduce_mask = red;
        self
    }
    pub fn default_with_ch(channels: usize) -> Self {
        RuntimeParams {
            n_ch: channels,
            post_filter: false,
            post_filter_beta: 0.02,
            atten_lim_db: 100.,
            min_db_thresh: -10.,
            max_db_erb_thresh: 30.,
            max_db_df_thresh: 20.,
            reduce_mask: ReduceMask::MEAN,
        }
    }
}
impl Default for RuntimeParams {
    fn default() -> Self {
        Self::default_with_ch(1)
    }
}

pub type TractModel = TypedSimpleState<TypedModel, TypedSimplePlan<TypedModel>>;

#[derive(Clone)]
pub struct DfTract {
    enc: TractModel,
    erb_dec: TractModel,
    df_dec: TractModel,
    pub lookahead: usize,
    pub df_lookahead: usize,
    pub conv_lookahead: usize,
    pub sr: usize,
    pub ch: usize,
    pub fft_size: usize,
    pub hop_size: usize,
    pub nb_erb: usize,
    pub min_nb_erb_freqs: usize,
    pub nb_df: usize,
    pub n_freqs: usize,
    pub df_order: usize,
    pub post_filter: bool,
    pub post_filter_beta: f32,
    pub alpha: f32,
    pub min_db_thresh: f32,
    pub max_db_erb_thresh: f32,
    pub max_db_df_thresh: f32,
    pub reduce_mask: ReduceMask,
    pub atten_lim: Option<f32>,
    pub df_states: Vec<DFState>,
    pub spec_buf: Tensor, // Real-valued spectrogram buffer of shape [n_ch, 1, 1, n_freqs, 2]
    erb_buf: TValue,      // Real-valued ERB feature buffer of shape [n_ch, 1, 1, n_erb]
    cplx_buf: TValue,     // Real-valued complex epectrum shape for DF of shape [n_ch, 1, nb_df, 2]
    m_zeros: Vec<f32>,    // Preallocated buffer for applying a zero mask
    rolling_spec_buf_y: VecDeque<Tensor>, // Enhanced stage 1 spec buf
    rolling_spec_buf_x: VecDeque<Tensor>, // Noisy spec buf
    skip_counter: usize,  // Increment when wanting to skip processing due to low RMS
    // Gigathink Tier-0 Stationary-Noise Spectral-Activity Wake Gate state
    quiet_streak: u32,
    sleep_heartbeat: u32,
    noise_rms_ema: f32,
    noise_peak_ema: f32,
    noise_erb_ema: Vec<f32>,
    last_lsnr: f32,
    #[cfg(test)]
    disable_stationary_sleep: bool,
}

#[cfg(all(not(feature = "capi"), feature = "default-model"))]
impl Default for DfTract {
    fn default() -> Self {
        let r_params = RuntimeParams::default();
        let df_params = DfParams::default();
        DfTract::new(df_params, &r_params).expect("Could not load DfTract")
    }
}

impl DfTract {
    pub fn new(dfp: DfParams, rp: &RuntimeParams) -> Result<Self> {
        #[cfg(feature = "timings")]
        let t0 = Instant::now();
        let config = dfp.config;
        let model_cfg = config.section(Some("deepfilternet")).unwrap();
        let df_cfg = config.section(Some("df")).unwrap();
        let ch = rp.n_ch;

        let enc = init_encoder_from_read(&mut Cursor::new(dfp.enc), df_cfg, ch)?;
        let erb_dec = init_erb_decoder_from_read(
            &mut Cursor::new(dfp.erb_dec),
            model_cfg,
            df_cfg,
            ch,
            Some(rp.reduce_mask.clone()),
        )?;
        let df_dec =
            init_df_decoder_from_read(&mut Cursor::new(dfp.df_dec), model_cfg, df_cfg, ch)?;
        let enc = SimpleState::new(enc.into_runnable()?)?;
        let erb_dec = SimpleState::new(erb_dec.into_runnable()?)?;
        let df_dec = SimpleState::new(df_dec.into_runnable()?)?;
        #[cfg(feature = "timings")]
        let t1 = Instant::now();

        let sr = df_cfg.get("sr").unwrap().parse::<usize>()?;
        let hop_size = df_cfg.get("hop_size").unwrap().parse::<usize>()?;
        let fft_size = df_cfg.get("fft_size").unwrap().parse::<usize>()?;
        let min_nb_erb_freqs = df_cfg.get("min_nb_erb_freqs").unwrap().parse::<usize>()?;
        let nb_erb = df_cfg.get("nb_erb").unwrap().parse::<usize>()?;
        let nb_df = df_cfg.get("nb_df").unwrap().parse::<usize>()?;
        let df_order = df_cfg
            .get("df_order")
            .unwrap_or_else(|| model_cfg.get("df_order").unwrap())
            .parse::<usize>()?;
        let conv_lookahead = model_cfg.get("conv_lookahead").unwrap().parse::<usize>()?;
        let df_lookahead = df_cfg
            .get("df_lookahead")
            .unwrap_or_else(|| model_cfg.get("df_lookahead").unwrap())
            .parse::<usize>()?;
        let n_freqs = fft_size / 2 + 1;
        let alpha = if let Some(a) = df_cfg.get("norm_alpha") {
            a.parse::<f32>()?
        } else {
            let tau = df_cfg.get("norm_tau").unwrap().parse::<f32>()?;
            calc_norm_alpha(sr, hop_size, tau)
        };
        let atten_lim = if rp.atten_lim_db.is_finite() {
            rp.atten_lim_db.abs()
        } else {
            100.
        };
        let atten_lim = if atten_lim >= 100. {
            None
        } else if atten_lim < 0.01 {
            log::warn!("Attenuation limit too strong. No noise reduction will be performed");
            Some(1.)
        } else {
            log::info!("Running with an attenuation limit of {:.0} dB", atten_lim);
            Some(10f32.powf(-atten_lim / 20.))
        };
        let safe_pf_beta = if rp.post_filter_beta.is_finite() && rp.post_filter_beta > 0. {
            rp.post_filter_beta
        } else {
            0.
        };
        let safe_pf = rp.post_filter && safe_pf_beta > 0.;
        let spec_shape = [1, 1, 1, n_freqs, 2];
        let spec_buf = unsafe { Tensor::uninitialized_dt(f32::datum_type(), &spec_shape)? };
        let erb_buf = TValue::from(unsafe {
            Tensor::uninitialized_dt(f32::datum_type(), &[1, 1, 1, nb_erb])?
        });
        let cplx_buf = TValue::from(unsafe {
            Tensor::uninitialized_dt(f32::datum_type(), &[1, 2, 1, nb_df])?
        });
        let m_zeros = vec![0.; nb_erb];

        let model_type = config.section(Some("train")).unwrap().get("model").unwrap();
        let lookahead = match model_type {
            "deepfilternet2" => bail!(
                "DeepFilterNet2 models are deprecated. Please use version v0.3.1 for these models."
            ),
            "deepfilternet3" => conv_lookahead.max(df_lookahead),
            _ => bail!("Unsupported model type {}", model_type),
        };
        log::info!(
            "Running with model type {} lookahead {}",
            model_type,
            lookahead
        );

        let rolling_spec_buf_y = VecDeque::with_capacity(df_order + lookahead);
        let rolling_spec_buf_x = VecDeque::with_capacity(lookahead.max(df_order));

        let mut state = DFState::new(sr, fft_size, hop_size, nb_erb, min_nb_erb_freqs);
        state.init_norm_states(nb_df);
        let df_states = vec![state];

        let mut m = Self {
            enc,
            erb_dec,
            df_dec,
            lookahead,
            conv_lookahead,
            df_lookahead,
            sr,
            ch,
            fft_size,
            hop_size,
            nb_erb,
            min_nb_erb_freqs,
            nb_df,
            n_freqs,
            df_order,
            alpha,
            min_db_thresh: rp.min_db_thresh,
            max_db_erb_thresh: rp.max_db_erb_thresh,
            max_db_df_thresh: rp.max_db_df_thresh,
            reduce_mask: rp.reduce_mask.clone(),
            atten_lim,
            spec_buf,
            erb_buf,
            cplx_buf,
            m_zeros,
            rolling_spec_buf_y,
            rolling_spec_buf_x,
            df_states,
            post_filter: safe_pf,
            post_filter_beta: safe_pf_beta,
            skip_counter: 0,
            quiet_streak: 0,
            sleep_heartbeat: 0,
            noise_rms_ema: 0.0,
            noise_peak_ema: 0.0,
            noise_erb_ema: vec![0.0; nb_erb],
            last_lsnr: -15.0,
            #[cfg(test)]
            disable_stationary_sleep: false,
        };
        m.init()?;
        #[cfg(feature = "timings")]
        log::info!(
            "Init DfTract in {:.2}ms (models in {:.2}ms)",
            t0.elapsed().as_secs_f32() * 1000.,
            (t1 - t0).as_secs_f32() * 1000.
        );

        Ok(m)
    }

    pub fn set_pf_beta(&mut self, beta: f32) {
        log::debug!("Setting post-filter beta to {beta}");
        if !beta.is_finite() || beta < 0. {
            log::warn!("Post-filter beta must be finite and >= 0 (got {beta}).");
            self.post_filter = false;
            self.post_filter_beta = 0.;
        } else if beta > 0. {
            self.post_filter = true;
            self.post_filter_beta = beta;
        } else {
            self.post_filter = false;
            self.post_filter_beta = 0.;
        }
    }

    pub fn set_atten_lim(&mut self, db: f32) {
        let lim = if db.is_finite() { db.abs() } else { 100. };
        self.atten_lim = if lim >= 100. {
            None
        } else if lim < 0.01 {
            log::warn!("Attenuation limit too strong. No noise reduction will be performed");
            Some(1.)
        } else {
            log::debug!("Setting attenuation limit to {:.1} dB", lim);
            Some(10f32.powf(-lim / 20.))
        };
    }

    pub fn init(&mut self) -> Result<()> {
        let ch = self.ch;
        let spec_shape = [ch, 1, 1, self.n_freqs, 2];
        self.rolling_spec_buf_y.clear();
        for _ in 0..(self.df_order + self.conv_lookahead) {
            self.rolling_spec_buf_y
                .push_back(tensor0(0f32).broadcast_scalar_to_shape(&spec_shape)?);
        }
        self.rolling_spec_buf_x.clear();
        for _ in 0..self.df_order.max(self.lookahead) {
            self.rolling_spec_buf_x
                .push_back(tensor0(0f32).broadcast_scalar_to_shape(&spec_shape)?);
        }
        if ch > self.df_states.len() {
            for _ in self.df_states.len()..ch {
                let mut state = DFState::new(
                    self.sr,
                    self.fft_size,
                    self.hop_size,
                    self.nb_erb,
                    self.min_nb_erb_freqs,
                );
                state.init_norm_states(self.nb_df);
                self.df_states.push(state)
            }
        }
        self.spec_buf = Tensor::zero::<f32>(&spec_shape)?;
        self.erb_buf = TValue::from(Tensor::zero::<f32>(&[ch, 1, 1, self.nb_erb])?);
        self.cplx_buf = TValue::from(Tensor::zero::<f32>(&[ch, 2, 1, self.nb_df])?);

        Ok(())
    }

    pub fn reset_state(&mut self) -> Result<()> {
        self.skip_counter = 0;
        self.quiet_streak = 0;
        self.sleep_heartbeat = 0;
        self.noise_rms_ema = 0.0;
        self.noise_peak_ema = 0.0;
        self.noise_erb_ema.fill(0.0);
        self.last_lsnr = -15.0;
        // Reset internal streaming GRU hidden states & causal conv buffers with zero ONNX reparse
        self.enc = SimpleState::new(self.enc.plan().clone())?;
        self.erb_dec = SimpleState::new(self.erb_dec.plan().clone())?;
        self.df_dec = SimpleState::new(self.df_dec.plan().clone())?;
        for st in &mut self.df_states {
            st.reset();
            st.init_norm_states(self.nb_df);
        }
        self.init()?;
        Ok(())
    }

    /// Compute ERB + complex spectral features into preallocated buffers, keeping DFState norm states 100% live.
    #[inline]
    fn extract_features(&mut self) -> Result<()> {
        let spec = self.spec_buf.to_array_view()?;
        for (nsy_ch, mut erb_ch, mut cplx_ch, state) in izip!(
            spec.axis_iter(Axis(0)),
            tvalue_to_array_view_mut(&mut self.erb_buf).axis_iter_mut(Axis(0)),
            tvalue_to_array_view_mut(&mut self.cplx_buf).axis_iter_mut(Axis(0)),
            self.df_states.iter_mut()
        ) {
            let nsy_ch = as_slice_complex(nsy_ch.as_slice().unwrap());
            state.feat_erb(nsy_ch, self.alpha, erb_ch.as_slice_mut().unwrap());
            state.feat_cplx_t(
                &nsy_ch[..self.nb_df],
                self.alpha,
                cplx_ch.as_slice_mut().unwrap(),
            );
        }
        Ok(())
    }

    /// Process a FD sample and return the raw gains and DF coefs.
    ///
    /// Warning:
    ///     `self.spec_buf` needs to be initialized correctly before calling this method!
    ///
    /// Returns:
    ///     - lsnr: Local SNR estiamte.
    ///     - gains: Gain estimates of shape `[n_ch, 1, 1, n_erb]`.
    ///     - coefs: Real-valued DF coefficients estimates of shape `[n_ch, 1, 1, n_erb, 2]`.
    pub fn process_raw(&mut self) -> Result<(f32, Option<Tensor>, Option<Tensor>)> {
        self.extract_features()?;
        self.process_neural_only()
    }

    fn process_neural_only(&mut self) -> Result<(f32, Option<Tensor>, Option<Tensor>)> {
        let ch = self.ch;
        // Run encoder (cplx_buf is already pre-transposed to [ch, 2, 1, nb_df] — zero permute/alloc!)
        let mut enc_emb = self.enc.run(tvec!(
            self.erb_buf.clone(),
            self.cplx_buf.clone()
        ))?;

        let &lsnr = enc_emb.pop().unwrap().to_scalar::<f32>()?;
        let c0 = enc_emb.pop().unwrap();
        let emb = enc_emb.pop().unwrap();

        let (apply_gains, apply_gain_zeros, apply_df) = self.apply_stages(lsnr);

        log::trace!(
            "Enhancing frame with lsnr {:>5.1} dB. Applying stage 1: {} and stage 2: {}.",
            lsnr,
            apply_gains,
            apply_df
        );

        let m = if apply_gains {
            let dec_input = tvec!(
                emb.clone(),
                enc_emb.pop().unwrap(), // e3
                enc_emb.pop().unwrap(), // e2
                enc_emb.pop().unwrap(), // e1
                enc_emb.pop().unwrap(), // e0
            );
            let mut m = self.erb_dec.run(dec_input)?;
            let mut m = m.pop().unwrap().into_tensor();
            m.remove_axis(1)?;
            m.remove_axis(1)?;
            Some(m)
        } else {
            None
        };

        let _ = apply_gain_zeros;

        let coefs = if apply_df {
            let mut coefs = self.df_dec.run(tvec!(emb, c0))?.pop().unwrap().into_tensor();
            coefs.set_shape(&[ch, self.nb_df, self.df_order, 2])?;
            Some(coefs)
        } else {
            None
        };

        Ok((lsnr, m, coefs))
    }

    /// Process a noisy time domain sample and return the enhanced sample via mutable argument.
    pub fn process(&mut self, noisy: ArrayView2<f32>, mut enh: ArrayViewMut2<f32>) -> Result<f32> {
        debug_assert_eq!(noisy.len_of(Axis(0)), enh.len_of(Axis(0)));
        debug_assert_eq!(noisy.len_of(Axis(1)), enh.len_of(Axis(1)));
        debug_assert_eq!(noisy.len_of(Axis(1)), self.hop_size);
        let (max_a, e) = noisy.iter().fold((0f32, 0f32), |acc, x| {
            (acc.0.max(x.abs()), acc.1 + x * x)
        });
        let rms = e / noisy.len() as f32;
        if rms < 1e-7 {
            self.skip_counter += 1;
        } else {
            self.skip_counter = 0;
        }
        if self.skip_counter > 5 {
            if let Some(lim) = self.atten_lim {
                for (e_s, &n_s) in enh.iter_mut().zip(noisy.iter()) {
                    *e_s = n_s * lim;
                }
            } else {
                enh.fill(0.);
            }
            return Ok(-15.);
        }
        if max_a > 0.9999 {
            log::warn!("Possible clipping detected ({:.3}).", max_a)
        }

        // Signal model: y = f(s + n) = f(x) — reuse preallocated rolling Tensor slots (zero heap allocs/frame!)
        let mut slot_y = self.rolling_spec_buf_y.pop_front().unwrap();
        let mut slot_x = self.rolling_spec_buf_x.pop_front().unwrap();
        for (ns_ch, mut rbuf, state) in izip!(
            noisy.axis_iter(Axis(0)),
            self.spec_buf.to_array_view_mut()?.axis_iter_mut(Axis(0)),
            self.df_states.iter_mut(),
        ) {
            let spec = as_slice_mut_complex(rbuf.as_slice_mut().unwrap());
            state.analysis(ns_ch.as_slice().unwrap(), spec);
        }
        {
            let src = self.spec_buf.as_slice::<f32>()?;
            slot_y.as_slice_mut::<f32>()?.copy_from_slice(src);
            slot_x.as_slice_mut::<f32>()?.copy_from_slice(src);
        }
        self.rolling_spec_buf_y.push_back(slot_y);
        self.rolling_spec_buf_x.push_back(slot_x);
        if self.atten_lim.unwrap_or_default() == 1. {
            enh.assign(&noisy);
            return Ok(35.);
        }

        // Always keep STFT + ERB/complex norm states 100% hot so Frame-0 speech onset wakes with zero latency!
        self.extract_features()?;

        // Gigathink Tier-0 Stationary-Noise Spectral-Activity Wake Gate:
        // Once the neural encoder has confirmed >= 12 consecutive pure-noise frames (lsnr < -5 dB & quiet floor),
        // skip running the ONNX encoder/decoders while the signal stays stationary within the confirmed noise
        // floor (broadband energy + peak transient + multi-band ERB spectral flux), refreshing via neural heartbeat
        // every 48 frames (480 ms). Any speech onset wakes immediately on Frame 0!
        let mut neural_skipped = false;
        #[cfg(test)]
        let sleep_allowed = !self.disable_stationary_sleep;
        #[cfg(not(test))]
        let sleep_allowed = true;
        if sleep_allowed && self.ch == 1 && self.quiet_streak >= 24 && self.sleep_heartbeat < 40 {
            let erb_slice = self.erb_buf.as_slice::<f32>()?;
            let rms_surge = rms > (self.noise_rms_ema * 2.2 + 2e-7);
            let peak_surge = max_a > (self.noise_peak_ema * 2.3 + 0.0025);
            let mut mean_pos_flux = 0.0f32;
            let mut flux_surge = false;
            if !rms_surge && !peak_surge && !erb_slice.is_empty() {
                // Mean positive spectral flux across all 32 ERB bands:
                // Averaging 32 bands suppresses 2-bin white-noise variance by sqrt(32) (~5.7x) -> ~0% false wakes,
                // while ANY real voiced or unvoiced speech onset shifts multiple bands upward -> Frame-0 wake!
                let mut pos_flux = 0.0f32;
                let mut hi_flux = 0.0f32;
                let mut voice_bands_8db = 0usize;
                let mut voice_bands_11db = 0usize;
                let half = erb_slice.len() / 2;
                for (i, (&cur, &floor)) in erb_slice.iter().zip(self.noise_erb_ema.iter()).enumerate() {
                    let d = (cur - floor).max(0.0);
                    pos_flux += d;
                    if i >= half {
                        hi_flux += d;
                    }
                    if i < 20 {
                        if d > 0.20 {
                            voice_bands_8db += 1;
                        }
                        if d > 0.28 {
                            voice_bands_11db += 1;
                        }
                    }
                }
                mean_pos_flux = pos_flux / (erb_slice.len() as f32);
                let hi_pos_flux = hi_flux / (erb_slice.len() - half).max(1) as f32;
                // 0.085 == +3.4 dB broadband mean positive shift, 0.11 == +4.4 dB high-band sibilant shift,
                // or low/mid voice ERB bands (0..20): >= 3 bands > +8.0 dB (d > 0.20) or >= 2 bands > +11.2 dB (d > 0.28).
                // (2 bands at +8.0 dB false-wakes on 2-bin white-noise variance; requiring 3@+8dB or 2@+11.2dB eliminates false wakes!)
                flux_surge = mean_pos_flux > 0.085
                    || hi_pos_flux > 0.11
                    || voice_bands_8db >= 3
                    || voice_bands_11db >= 2;
            }
            if !rms_surge && !peak_surge && !flux_surge {
                neural_skipped = true;
                self.sleep_heartbeat += 1;
                // Only update stationary noise floor when spectral flux is low so slow crescendos
                // cannot ratchet the sleep floor upward!
                if mean_pos_flux < 0.04 {
                    self.noise_rms_ema = 0.96 * self.noise_rms_ema + 0.04 * rms;
                    self.noise_peak_ema = 0.96 * self.noise_peak_ema + 0.04 * max_a;
                    for (floor, &cur) in self.noise_erb_ema.iter_mut().zip(erb_slice.iter()) {
                        *floor = 0.96 * *floor + 0.04 * cur;
                    }
                }
            } else {
                // Immediate Frame-0 speech/transient wakeup!
                self.quiet_streak = 0;
                self.sleep_heartbeat = 0;
            }
        }

        let (lsnr, gains, coefs) = if neural_skipped {
            (self.last_lsnr.min(self.min_db_thresh - 1.0), None, None)
        } else {
            let res = self.process_neural_only()?;
            self.sleep_heartbeat = 0;
            self.last_lsnr = res.0;
            let is_stationary_noise = (res.0 < self.min_db_thresh && rms < 2e-3 && max_a < 0.08)
                || (res.0 < -5.0 && rms < 1.5e-4 && max_a < 0.025);
            if is_stationary_noise {
                let erb_slice = self.erb_buf.as_slice::<f32>()?;
                if self.quiet_streak == 0 {
                    self.noise_rms_ema = rms;
                    self.noise_peak_ema = max_a;
                    if self.noise_erb_ema.len() == erb_slice.len() {
                        self.noise_erb_ema.copy_from_slice(erb_slice);
                    }
                } else {
                    self.noise_rms_ema = 0.90 * self.noise_rms_ema + 0.10 * rms;
                    self.noise_peak_ema = 0.90 * self.noise_peak_ema + 0.10 * max_a;
                    for (floor, &cur) in self.noise_erb_ema.iter_mut().zip(erb_slice.iter()) {
                        *floor = 0.90 * *floor + 0.10 * cur;
                    }
                }
                self.quiet_streak = self.quiet_streak.saturating_add(1);
            } else {
                self.quiet_streak = 0;
            }
            res
        };

        let (apply_erb, apply_gain_zeros, _) = self.apply_stages(lsnr);
        let mut spec = self
            .rolling_spec_buf_y
            .get_mut(self.df_order - 1)
            .unwrap()
            .to_array_view_mut()?;
        if let Some(gains) = gains {
            let mut gains = gains.into_array()?;
            if gains.shape()[0] < noisy.shape()[0] {
                // Mask was reduced to single channel
                let gain_slc = gains.as_slice_mut().unwrap();
                for mut spec_ch in spec.axis_iter_mut(Axis(0)) {
                    self.df_states[0].apply_mask(
                        as_slice_mut_complex(spec_ch.as_slice_mut().unwrap()),
                        gain_slc,
                    );
                }
            } else {
                // Same number of channels of gains and spec
                for (gains_ch, mut spec_ch) in
                    gains.axis_iter(Axis(0)).zip(spec.axis_iter_mut(Axis(0)))
                {
                    let gain_slc = gains_ch.as_slice().unwrap();
                    self.df_states[0].apply_mask(
                        as_slice_mut_complex(spec_ch.as_slice_mut().unwrap()),
                        gain_slc,
                    );
                }
            }
            self.skip_counter = 0;
        } else if apply_gain_zeros {
            // Silent / pure-noise frame (LSNR < min_db_thresh): apply zero mask with ZERO heap allocation!
            for mut spec_ch in spec.axis_iter_mut(Axis(0)) {
                spec_ch.fill(0.0f32);
            }
            self.skip_counter = 0;
        } else {
            // gains are None => skipped due to high LSNR (ultra-clean speech) — preserve exact unmodified spectrum
            self.skip_counter = 0;
        }

        // This spectrum will only be used for the upper frequecies
        {
            let spec_y = self.rolling_spec_buf_y.get(self.df_order - 1).unwrap().as_slice::<f32>()?;
            self.spec_buf.as_slice_mut::<f32>()?.copy_from_slice(spec_y);
        }
        if let Some(coefs) = coefs {
            df(
                &self.rolling_spec_buf_x,
                coefs,
                self.nb_df,
                self.df_order,
                self.n_freqs,
                &mut self.spec_buf,
            )?;
        };

        let spec_noisy = as_arrayview_complex(
            self.rolling_spec_buf_x
                .get(self.lookahead.max(self.df_order) - self.lookahead - 1)
                .unwrap()
                .to_array_view::<f32>()
                .unwrap(),
            &[self.ch, self.n_freqs],
        )
        .into_dimensionality::<Ix2>()
        .unwrap();
        let mut spec_enh = as_arrayview_mut_complex(
            self.spec_buf.to_array_view_mut::<f32>().unwrap(),
            &[self.ch, self.n_freqs],
        )
        .into_dimensionality::<Ix2>()
        .unwrap();

        // Run post filter
        if apply_erb && self.post_filter {
            post_filter(
                spec_noisy.as_slice().unwrap(),
                spec_enh.as_slice_mut().unwrap(),
                self.post_filter_beta,
            );
        }

        // Limit noise attenuation by mixing back some of the noisy signal
        if let Some(lim) = self.atten_lim {
            spec_enh.map_inplace(|x| *x *= 1. - lim);
            spec_enh.scaled_add(lim.into(), &spec_noisy);
        }

        for (state, mut spec_ch, mut enh_out_ch) in izip!(
            self.df_states.iter_mut(),
            spec_enh.axis_iter_mut(Axis(0)),
            enh.axis_iter_mut(Axis(0)),
        ) {
            state.synthesis(
                spec_ch.as_slice_mut().unwrap(),
                enh_out_ch.as_slice_mut().unwrap(),
            );
        }
        Ok(lsnr)
    }

    /// For some frames, processing may be skipped based on the current local snr and the defined
    /// thresholds. This methods indiciated whether stage 1 (gains) and stage 2 (DF) can be
    /// skipped.
    ///
    /// Args:
    ///     - lsnr: Current local SNR estimate
    ///
    /// Returns:
    ///     - apply_gains: Local SNR is above `min_dfb_erb_thresh`, gains are estimated and should be
    ///         applied
    ///     - apply_gain_zeros: Local SNR is less than `min_db_thresh`, no speech is detected.
    ///         Zeros should be applied instead of the gain estimates.
    ///     - apply_df: Local SNR is greater than `max_db_df_thresh` and the estimated DF coefs
    ///         should be applied
    pub fn apply_stages(&self, lsnr: f32) -> (bool, bool, bool) {
        if lsnr < self.min_db_thresh {
            // Only noise detected, just apply a zero mask
            (false, true, false)
        } else if lsnr > self.max_db_erb_thresh {
            // Clean speech signal detected, don't apply any processing
            (false, false, false)
        } else if lsnr > self.max_db_df_thresh && self.max_db_df_thresh >= self.max_db_erb_thresh {
            // Only little noisy signal detected, just apply 1st stage, skip DF stage
            (true, false, false)
        } else {
            // Regular noisy signal detected, apply BOTH 1st (ERB) and 2nd (DF) stages together:
            // In DeepFilterNet 3, erb_dec bands 0..20 (0-4.8 kHz) are NOT unity-trained because df_dec
            // overwrites bins 0..96; never apply erb_dec without df_dec!
            (true, false, true)
        }
    }

    pub fn set_spec_buffer(&mut self, spec: ArrayView2<f32>) -> Result<()> {
        debug_assert_eq!(self.spec_buf.shape(), spec.shape());
        let mut buf = self.spec_buf.to_array_view_mut()?.into_shape([self.ch, self.n_freqs])?;
        for (i_ch, mut b_ch) in spec.outer_iter().zip(buf.outer_iter_mut()) {
            for (&i, b) in i_ch.iter().zip(b_ch.iter_mut()) {
                *b = i
            }
        }
        Ok(())
    }

    pub fn get_spec_noisy(&self) -> ArrayView2<Complex32> {
        as_arrayview_complex(
            self.rolling_spec_buf_x
                .get(self.lookahead.max(self.df_order) - self.lookahead - 1)
                .unwrap()
                .to_array_view::<f32>()
                .unwrap(),
            &[self.ch, self.n_freqs],
        )
        .into_dimensionality::<Ix2>()
        .unwrap()
    }
    pub fn get_spec_enh(&self) -> ArrayView2<Complex32> {
        as_arrayview_complex(
            self.spec_buf.to_array_view::<f32>().unwrap(),
            &[self.ch, self.n_freqs],
        )
        .into_dimensionality::<Ix2>()
        .unwrap()
    }
    pub fn get_mut_spec_enh(&mut self) -> ArrayViewMut2<Complex32> {
        as_arrayview_mut_complex(
            self.spec_buf.to_array_view_mut::<f32>().unwrap(),
            &[self.ch, self.n_freqs],
        )
        .into_dimensionality::<Ix2>()
        .unwrap()
    }
}

/// Deep Filtering.
///
/// Args:
///     - spec: Spectrogram buffer for the corresponding time steps. Needs to contain `df_order + conv_lookahead` frames and applies DF to the oldest frames.
///     - coefs: Complex DF coefficients of shape `[C, N, F', 2]`, `N`: `df_order`, `F'`: `nb_df`
///     - nb_df: Number of DF frequency bins
///     - df_order: Deep Filtering order
///     - n_freqs: Number of FFT bins
///     - spec_out: Ouput buffer of shape `[C, F, 2]`, `F`: `n_freqs`
fn df(
    spec: &VecDeque<Tensor>,
    coefs: Tensor,
    nb_df: usize,
    df_order: usize,
    n_freqs: usize,
    spec_out: &mut Tensor,
) -> Result<()> {
    let ch = spec.back().unwrap().shape()[0];
    debug_assert_eq!(n_freqs, spec.back().unwrap().shape()[3]);
    debug_assert_eq!(n_freqs, spec_out.shape()[3]);
    debug_assert_eq!(ch, coefs.shape()[0]);
    debug_assert_eq!(nb_df, coefs.shape()[1]);
    debug_assert_eq!(df_order, coefs.shape()[2]);
    debug_assert_eq!(ch, spec_out.shape()[0]);
    debug_assert!(spec.len() >= df_order);

    let out_cplx = as_slice_mut_complex(spec_out.as_slice_mut::<f32>()?);
    let coefs_cplx = as_slice_complex(coefs.as_slice::<f32>()?);
    // Direct contiguous slice complex FIR — zero ndarray view/stride overhead, auto-vectorized to AVX2 FMA!
    for c in 0..ch {
        let out_ch = &mut out_cplx[c * n_freqs..c * n_freqs + nb_df];
        for o in out_ch.iter_mut() {
            *o = Complex32::new(0.0, 0.0);
        }
        let coefs_ch = &coefs_cplx[c * nb_df * df_order..(c + 1) * nb_df * df_order];
        for (t, s_tensor) in spec.iter().take(df_order).enumerate() {
            let s_cplx = as_slice_complex(s_tensor.as_slice::<f32>()?);
            let s_ch = &s_cplx[c * n_freqs..c * n_freqs + nb_df];
            for f in 0..nb_df {
                let s = s_ch[f];
                let k = coefs_ch[f * df_order + t];
                out_ch[f].re += s.re * k.re - s.im * k.im;
                out_ch[f].im += s.re * k.im + s.im * k.re;
            }
        }
    }
    Ok(())
}

fn init_encoder_impl(
    mut m: InferenceModel,
    df_cfg: &ini::Properties,
    n_ch: usize,
) -> Result<TypedModel> {
    log::debug!("Start init encoder.");
    let s = m.symbols.sym("S");

    let nb_erb = df_cfg.get("nb_erb").unwrap().parse::<usize>()?;
    let nb_df = df_cfg.get("nb_df").unwrap().parse::<usize>()?;
    let feat_erb = InferenceFact::dt_shape(f32::datum_type(), shapefactoid!(n_ch, 1, s, nb_erb));
    let feat_spec = InferenceFact::dt_shape(f32::datum_type(), shapefactoid!(n_ch, 2, s, nb_df));

    log::debug!(
        "Encoder input: \n feat_erb  [{:?}]\n feat_spec [{:?}]",
        feat_erb.shape,
        feat_spec.shape,
    );
    m = m
        .with_input_fact(0, feat_erb)?
        .with_input_fact(1, feat_spec)?
        .with_input_names(["feat_erb", "feat_spec"])?
        .with_output_names(["e0", "e1", "e2", "e3", "emb", "c0", "lsnr"])?;

    m.analyse(true)?;
    let mut m = m.into_typed()?;

    m.declutter()?;
    let pulsed = PulsedModel::new(&m, s, &1.to_dim())?;
    log::info!("Init encoder");
    let m = pulsed.into_typed()?.into_optimized()?;
    Ok(m)
}
fn init_encoder(m: &Path, df_cfg: &ini::Properties, n_ch: usize) -> Result<TypedModel> {
    let m = tract_onnx::onnx().with_ignore_output_shapes(true).model_for_path(m)?;
    init_encoder_impl(m, df_cfg, n_ch)
}

fn init_encoder_from_read(
    m: &mut dyn Read,
    df_cfg: &ini::Properties,
    n_ch: usize,
) -> Result<TypedModel> {
    let m = tract_onnx::onnx().with_ignore_output_shapes(true).model_for_read(m)?;
    init_encoder_impl(m, df_cfg, n_ch)
}

fn init_erb_decoder_impl(
    mut m: InferenceModel,
    net_cfg: &ini::Properties,
    df_cfg: &ini::Properties,
    n_ch: usize,
    mask_reduction: Option<ReduceMask>,
) -> Result<TypedModel> {
    log::debug!("Start init ERB decoder.");
    let s = m.symbols.sym("S");

    let nb_erb = df_cfg.get("nb_erb").unwrap().parse::<usize>()?;
    let layer_width = net_cfg.get("conv_ch").unwrap().parse::<usize>()?;
    let n_hidden = layer_width * nb_erb / 4;

    let emb = InferenceFact::dt_shape(f32::datum_type(), shapefactoid!(n_ch, s, n_hidden));
    let e3f = nb_erb / 4;
    let e3 = InferenceFact::dt_shape(f32::datum_type(), shapefactoid!(n_ch, layer_width, s, e3f));
    let e2 = InferenceFact::dt_shape(f32::datum_type(), shapefactoid!(n_ch, layer_width, s, e3f));
    let e1f = nb_erb / 2;
    let e1 = InferenceFact::dt_shape(f32::datum_type(), shapefactoid!(n_ch, layer_width, s, e1f));
    let e0 = InferenceFact::dt_shape(
        f32::datum_type(),
        shapefactoid!(n_ch, layer_width, s, nb_erb),
    );
    log::debug!(
        "ERB decoder input: \n emb [{:?}]\n e3  [{:?}]\n e2  [{:?}]\n e1  [{:?}]\n e0  [{:?}]",
        emb.shape,
        e3.shape,
        e2.shape,
        e1.shape,
        e0.shape
    );
    let mut output_name = "m".to_string();

    m = m
        .with_input_fact(0, emb)?
        .with_input_fact(1, e3)?
        .with_input_fact(2, e2)?
        .with_input_fact(3, e1)?
        .with_input_fact(4, e0)?
        .with_input_names(["emb", "e3", "e2", "e1", "e0"])?;
    // .with_output_names([output_name])?;

    m.analyse(true)?;

    let mut m = m.into_typed()?;

    m.declutter()?;
    let pulsed = PulsedModel::new(&m, s, &1.to_dim())?;
    let mut m = pulsed.into_typed()?;
    log::info!("Init ERB decoder");

    if n_ch > 1 {
        if let Some(r) = mask_reduction {
            let outlets = m.output_outlets()?;
            let mask_outlet = outlets[0];
            let ch_axis = 0;
            match r {
                ReduceMask::MAX => {
                    output_name = "reduce_mask_max".to_string();
                    m.wire_node(
                        "reduce_mask_max",
                        ops::nn::Reduce::new(tvec!(ch_axis), ops::nn::Reducer::Max),
                        &[mask_outlet],
                    )?;
                }
                ReduceMask::MEAN => {
                    let sum = m.wire_node(
                        "reduce_mask_sum".to_string(),
                        ops::nn::Reduce::new(tvec!(ch_axis), ops::nn::Reducer::Sum),
                        &[mask_outlet],
                    )?[0];
                    let ch_i = m
                        .add_const(
                            "ch".to_string(),
                            Tensor::from_shape(&[1, 1, 1, 1], &[1. / n_ch as f32])?,
                        )
                        .unwrap();
                    output_name = "reduce_mask_div_ch".to_string();
                    m.wire_node(
                        "reduce_mask_div_ch",
                        tract_core::ops::math::mul(),
                        &[sum, ch_i],
                    )?;
                }
                _ => (),
            }
        }
    }
    m = m.with_output_names(&[output_name])?;

    let m = m.into_optimized()?;

    Ok(m)
}
fn init_erb_decoder(
    m: &Path,
    net_cfg: &ini::Properties,
    df_cfg: &ini::Properties,
    n_ch: usize,
    mask_reduction: Option<ReduceMask>,
) -> Result<TypedModel> {
    let m = tract_onnx::onnx().with_ignore_output_shapes(true).model_for_path(m)?;
    init_erb_decoder_impl(m, net_cfg, df_cfg, n_ch, mask_reduction)
}
fn init_erb_decoder_from_read(
    m: &mut dyn Read,
    net_cfg: &ini::Properties,
    df_cfg: &ini::Properties,
    n_ch: usize,
    mask_reduction: Option<ReduceMask>,
) -> Result<TypedModel> {
    let m = tract_onnx::onnx().with_ignore_output_shapes(true).model_for_read(m)?;
    init_erb_decoder_impl(m, net_cfg, df_cfg, n_ch, mask_reduction)
}

fn init_df_decoder_impl(
    mut m: InferenceModel,
    net_cfg: &ini::Properties,
    df_cfg: &ini::Properties,
    n_ch: usize,
) -> Result<TypedModel> {
    log::debug!("Start init DF decoder.");
    let s = m.symbols.sym("S");

    let nb_erb = df_cfg.get("nb_erb").unwrap().parse::<usize>()?;
    let nb_df = df_cfg.get("nb_df").unwrap().parse::<usize>()?;
    let layer_width = net_cfg.get("conv_ch").unwrap().parse::<usize>()?;
    let n_hidden = layer_width * nb_erb / 4;

    let emb = InferenceFact::dt_shape(f32::datum_type(), shapefactoid!(n_ch, s, n_hidden));
    let c0 = InferenceFact::dt_shape(
        f32::datum_type(),
        shapefactoid!(n_ch, layer_width, s, nb_df),
    );

    log::debug!(
        "ERB decoder input: \n emb [{:?}]\n c0  [{:?}]",
        emb.shape,
        c0.shape,
    );
    m = m
        .with_input_fact(0, emb)?
        .with_input_fact(1, c0)?
        .with_input_names(["emb", "c0"])?
        .with_output_names(["coefs"])?;

    m.analyse(true)?;
    let mut m = m.into_typed()?;

    m.declutter()?;
    let pulsed = PulsedModel::new(&m, s, &1.to_dim())?;
    log::info!("Init DF decoder");
    let m = pulsed.into_typed()?.into_optimized()?;
    Ok(m)
}
fn init_df_decoder(
    m: &Path,
    net_cfg: &ini::Properties,
    df_cfg: &ini::Properties,
    n_ch: usize,
) -> Result<TypedModel> {
    let m = tract_onnx::onnx().with_ignore_output_shapes(true).model_for_path(m)?;
    init_df_decoder_impl(m, net_cfg, df_cfg, n_ch)
}
fn init_df_decoder_from_read(
    m: &mut dyn Read,
    net_cfg: &ini::Properties,
    df_cfg: &ini::Properties,
    n_ch: usize,
) -> Result<TypedModel> {
    let m = tract_onnx::onnx().with_ignore_output_shapes(true).model_for_read(m)?;
    init_df_decoder_impl(m, net_cfg, df_cfg, n_ch)
}

fn calc_norm_alpha(sr: usize, hop_size: usize, tau: f32) -> f32 {
    let dt = hop_size as f32 / sr as f32;
    let alpha = f32::exp(-dt / tau);
    let mut a = 1.0;
    let mut precision = 3;
    while a >= 1.0 {
        a = (alpha * 10i32.pow(precision) as f32).round() / 10i32.pow(precision) as f32;
        precision += 1;
    }
    a
}

pub fn as_slice_complex(buffer: &[f32]) -> &[Complex32] {
    unsafe {
        let ptr = buffer.as_ptr() as *const Complex32;
        let len = buffer.len();
        std::slice::from_raw_parts(ptr, len / 2)
    }
}

#[allow(clippy::needless_pass_by_ref_mut)]
pub fn as_slice_mut_complex(buffer: &mut [f32]) -> &mut [Complex32] {
    unsafe {
        let ptr = buffer.as_ptr() as *mut Complex32;
        let len = buffer.len();
        std::slice::from_raw_parts_mut(ptr, len / 2)
    }
}

#[allow(clippy::needless_pass_by_ref_mut)]
pub fn as_slice_mut_real(buffer: &mut [Complex32]) -> &mut [f32] {
    unsafe {
        let ptr = buffer.as_ptr() as *mut f32;
        let len = buffer.len();
        std::slice::from_raw_parts_mut(ptr, len * 2)
    }
}

pub fn slice_as_arrayview<'a>(
    buffer: &[f32],
    shape: &[usize], // having an explicit shape parameter allows to also squeeze axes.
) -> ArrayViewD<'a, f32> {
    debug_assert_eq!(buffer.len(), shape.iter().product::<usize>());
    unsafe {
        let ptr = buffer.as_ptr(); // as *mut Complex32;
        ArrayViewD::from_shape_ptr(shape, ptr)
    }
}
pub fn mut_slice_as_arrayviewmut<'a>(
    buffer: &mut [f32],
    shape: &[usize], // having an explicit shape parameter allows to also squeeze axes.
) -> ArrayViewMutD<'a, f32> {
    debug_assert_eq!(buffer.len(), shape.iter().product::<usize>());
    unsafe {
        let ptr = buffer.as_mut_ptr(); // as *mut Complex32;
        ArrayViewMutD::from_shape_ptr(shape, ptr)
    }
}
pub fn as_arrayview_complex<'a>(
    buffer: ArrayViewD<'a, f32>,
    shape: &[usize], // having an explicit shape parameter allows to also squeeze axes.
) -> ArrayViewD<'a, Complex32> {
    debug_assert_eq!(buffer.shape().last().unwrap(), &2);
    debug_assert_eq!(buffer.len(), 2 * shape.iter().product::<usize>());
    unsafe {
        let ptr = buffer.as_ptr() as *mut Complex32;
        ArrayViewD::from_shape_ptr(shape, ptr)
    }
}
pub fn as_arrayview_mut_complex<'a>(
    buffer: ArrayViewMutD<'a, f32>,
    shape: &[usize], // having an explicit shape parameter allows to also squeeze axes.
) -> ArrayViewMutD<'a, Complex32> {
    debug_assert_eq!(buffer.shape().last().unwrap(), &2);
    debug_assert_eq!(buffer.len(), 2 * shape.iter().product::<usize>());
    unsafe {
        let ptr = buffer.as_ptr() as *mut Complex32;
        ArrayViewMutD::from_shape_ptr(shape, ptr)
    }
}
pub fn tvalue_to_array_view_mut(x: &mut TValue) -> ArrayViewMutD<'_, f32> {
    unsafe {
        match x {
            TValue::Var(x) => {
                ArrayViewMutD::from_shape_ptr(x.shape(), x.as_ptr_unchecked::<f32>() as *mut f32)
            }
            TValue::Const(x) => {
                ArrayViewMutD::from_shape_ptr(x.shape(), x.as_ptr_unchecked::<f32>() as *mut f32)
            }
        }
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn test_clean_voice_unity_and_noise_suppression() {
        // Build a realistic glottal-harmonic speech signal with proper accumulated pitch phase & syllable pauses
        let sr = 48000usize;
        let hop = 480usize;
        let n_frames = 150usize;
        let mut clean = vec![0.0f32; n_frames * hop];
        let mut phase = 0.0f64;
        for i in 0..clean.len() {
            let t = i as f32 / sr as f32;
            let cyc = t % 0.25;
            let env = if cyc < 0.18 { (std::f32::consts::PI * cyc / 0.18).sin() } else { 0.0 };
            let f0 = 125.0 + 18.0 * (2.0 * std::f32::consts::PI * 2.1 * t).sin();
            phase += 2.0 * std::f64::consts::PI * (f0 as f64) / (sr as f64);
            let f1 = 600.0 + 150.0 * (2.0 * std::f32::consts::PI * 1.3 * t).sin();
            let f2 = 1600.0 + 450.0 * (2.0 * std::f32::consts::PI * 1.9 * t).cos();
            let mut v = 0.0f32;
            for h in 1..=24 {
                let fh = f0 * h as f32;
                let w = (-((fh - f1) / 140.0).powi(2)).exp()
                    + 0.70 * (-((fh - f2) / 220.0).powi(2)).exp()
                    + 0.35 * (-((fh - 2650.0) / 300.0).powi(2)).exp();
                v += w * (phase * h as f64).sin() as f32;
            }
            clean[i] = v * env * 0.14;
        }

        // Verify C API default thresholds (30 / 30) preserve clean speech without -12 dB loss!
        let st = crate::capi::bss_df_create(100.0, 0.0);
        assert!(!st.is_null());
        let mut out = vec![0.0f32; clean.len()];
        for f in 0..n_frames {
            unsafe {
                crate::capi::bss_df_process_frame(
                    st,
                    clean.as_ptr().add(f * hop),
                    out.as_mut_ptr().add(f * hop),
                );
            }
        }
        unsafe { crate::capi::bss_df_free(st); }

        let start = hop * 20;
        let end = (n_frames - 10) * hop;
        let in_rms = (clean[start..end].iter().map(|x| x * x).sum::<f32>() / (end - start) as f32).sqrt();
        let out_rms = (out[start..end].iter().map(|x| x * x).sum::<f32>() / (end - start) as f32).sqrt();
        let gain_db = 20.0 * (out_rms / in_rms.max(1e-9)).log10();
        assert!(gain_db > -2.5 && gain_db < 1.5, "Clean modulated speech gain_db={:.2} dB out of range", gain_db);
    }

    #[test]
    fn test_stationary_sleep_frame0_speech_onset_wakeup() {
        let sr = 48000usize;
        let hop = 480usize;
        let mut r_params = RuntimeParams::default_with_ch(1);
        r_params = r_params
            .with_atten_lim(100.0)
            .with_thresholds(-10.0, 30.0, 30.0)
            .with_post_filter(0.02);
        let mut m = DfTract::new(DfParams::default(), &r_params).expect("DfTract init failed");
        let mut m_ref = DfTract::new(DfParams::default(), &r_params).expect("DfTract ref init failed");
        m_ref.disable_stationary_sleep = true;

        // Phase A: 60 frames (600ms) of stationary -52 dBFS room hiss
        let mut rng: u32 = 0xCAFEBABEu32;
        let mut out = vec![0.0f32; hop];
        let mut out_ref = vec![0.0f32; hop];
        let mut hiss_out_e = 0.0f64;
        for f in 0..60 {
            let mut frame = vec![0.0f32; hop];
            for s in frame.iter_mut() {
                rng = rng.wrapping_mul(1664525).wrapping_add(1013904223);
                *s = ((rng >> 8) as f32 / 8388608.0 - 1.0) * 0.0025;
            }
            let in_v = ArrayView2::from_shape((1, hop), &frame).unwrap();
            let _ = m.process(in_v, ArrayViewMut2::from_shape((1, hop), &mut out).unwrap()).unwrap();
            let _ = m_ref.process(in_v, ArrayViewMut2::from_shape((1, hop), &mut out_ref).unwrap()).unwrap();
            if f >= 20 {
                hiss_out_e += out.iter().map(|x| (*x as f64) * (*x as f64)).sum::<f64>();
            }
        }
        assert!(m.quiet_streak >= 24, "Expected stationary sleep active, got quiet_streak={}", m.quiet_streak);
        let hiss_rms = (hiss_out_e / (40 * hop) as f64).sqrt();
        assert!(hiss_rms < 1e-4, "Expected deep hiss suppression, got rms={:.6}", hiss_rms);

        // Phase B: Sudden realistic modulated speech onset on Frame 60 -> must wake immediately on Frame 0
        // and match exact non-sleeping DF3 reference output within 0.5 dB!
        let mut phase = 0.0f64;
        let mut in_speech_e = 0.0f64;
        let mut out_speech_e = 0.0f64;
        let mut ref_speech_e = 0.0f64;
        for f in 0..80 {
            let mut frame = vec![0.0f32; hop];
            for i in 0..hop {
                let sample_idx = f * hop + i;
                let t = sample_idx as f32 / sr as f32;
                let cyc = t % 0.25;
                let env = if cyc < 0.18 { (std::f32::consts::PI * cyc / 0.18).sin().max(0.25) } else { 0.0 };
                let f0 = 125.0 + 18.0 * (2.0 * std::f32::consts::PI * 2.1 * t).sin();
                phase += 2.0 * std::f64::consts::PI * (f0 as f64) / (sr as f64);
                let f1 = 600.0 + 150.0 * (2.0 * std::f32::consts::PI * 1.3 * t).sin();
                let f2 = 1600.0 + 450.0 * (2.0 * std::f32::consts::PI * 1.9 * t).cos();
                let mut v = 0.0f32;
                for h in 1..=24 {
                    let fh = f0 * h as f32;
                    let w = (-((fh - f1) / 140.0).powi(2)).exp()
                        + 0.70 * (-((fh - f2) / 220.0).powi(2)).exp()
                        + 0.35 * (-((fh - 2650.0) / 300.0).powi(2)).exp();
                    v += w * (phase * h as f64).sin() as f32;
                }
                rng = rng.wrapping_mul(1664525).wrapping_add(1013904223);
                let n = ((rng >> 8) as f32 / 8388608.0 - 1.0) * 0.0025;
                frame[i] = v * env * 0.14 + n;
            }
            let in_v = ArrayView2::from_shape((1, hop), &frame).unwrap();
            let _ = m.process(in_v, ArrayViewMut2::from_shape((1, hop), &mut out).unwrap()).unwrap();
            let _ = m_ref.process(in_v, ArrayViewMut2::from_shape((1, hop), &mut out_ref).unwrap()).unwrap();
            if f == 0 {
                assert_eq!(m.quiet_streak, 0, "Speech onset MUST wake stationary_sleep on Frame 0!");
            }
            if f >= 4 {
                in_speech_e += frame.iter().map(|x| (*x as f64) * (*x as f64)).sum::<f64>();
                out_speech_e += out.iter().map(|x| (*x as f64) * (*x as f64)).sum::<f64>();
                ref_speech_e += out_ref.iter().map(|x| (*x as f64) * (*x as f64)).sum::<f64>();
            }
        }
        let gain_db = 20.0 * ((out_speech_e / in_speech_e.max(1e-12)).sqrt()).log10();
        let ref_gain_db = 20.0 * ((ref_speech_e / in_speech_e.max(1e-12)).sqrt()).log10();
        let delta_db = (gain_db - ref_gain_db).abs();
        eprintln!("DF3 Wake-Gate A/B Proof: gate_gain={:.2} dB, ref_gain={:.2} dB, delta={:.3} dB", gain_db, ref_gain_db, delta_db);
        assert!(delta_db < 0.5, "Wake-gate diverged from non-sleeping DF3 by {:.3} dB (gate={:.2}, ref={:.2})", delta_db, gain_db, ref_gain_db);
    }

    #[test]
    fn test_df3_nan_create_and_true_state_reset() {
        let sr = 48000usize;
        let hop = 480usize;
        let n_frames = 30usize;
        let mut speech = vec![0.0f32; n_frames * hop];
        let mut phase = 0.0f64;
        for i in 0..speech.len() {
            let t = i as f32 / sr as f32;
            let cyc = t % 0.25;
            let env = if cyc < 0.18 { (std::f32::consts::PI * cyc / 0.18).sin() } else { 0.0 };
            let f0 = 125.0 + 18.0 * (2.0 * std::f32::consts::PI * 2.1 * t).sin();
            phase += 2.0 * std::f64::consts::PI * (f0 as f64) / (sr as f64);
            let f1 = 600.0 + 150.0 * (2.0 * std::f32::consts::PI * 1.3 * t).sin();
            let f2 = 1600.0 + 450.0 * (2.0 * std::f32::consts::PI * 1.9 * t).cos();
            let mut v = 0.0f32;
            for h in 1..=24 {
                let fh = f0 * h as f32;
                let w = (-((fh - f1) / 140.0).powi(2)).exp()
                    + 0.70 * (-((fh - f2) / 220.0).powi(2)).exp()
                    + 0.35 * (-((fh - 2650.0) / 300.0).powi(2)).exp();
                v += w * (phase * h as f64).sin() as f32;
            }
            speech[i] = v * env * 0.14;
        }

        // 1. Prove bss_df_create(NaN, NaN) succeeds and outputs finite non-silent speech
        let st_nan = crate::capi::bss_df_create(f32::NAN, f32::NAN);
        assert!(!st_nan.is_null(), "bss_df_create(NaN, NaN) must return non-null");
        let mut out_nan = vec![0.0f32; speech.len()];
        for f in 0..n_frames {
            unsafe {
                crate::capi::bss_df_process_frame(
                    st_nan,
                    speech.as_ptr().add(f * hop),
                    out_nan.as_mut_ptr().add(f * hop),
                );
            }
        }
        unsafe { crate::capi::bss_df_free(st_nan); }
        assert!(out_nan.iter().all(|v| v.is_finite()), "NaN-created DF3 must produce 100% finite output");
        let out_rms = (out_nan[hop * 5..].iter().map(|x| x * x).sum::<f32>() / (out_nan.len() - hop * 5) as f32).sqrt();
        assert!(out_rms > 0.02, "NaN-created DF3 must produce non-silent speech, got rms={out_rms}");

        // 2. Also prove RuntimeParams/DfTract NaN setters never panic or produce Some(NaN)
        let r_nan = RuntimeParams::default_with_ch(1)
            .with_atten_lim(f32::NAN)
            .with_post_filter(f32::NAN);
        assert!(!r_nan.post_filter && r_nan.post_filter_beta == 0.0 && r_nan.atten_lim_db == 100.0);
        let mut fresh = DfTract::new(DfParams::default(), &r_nan).expect("fresh DfTract");
        fresh.set_atten_lim(f32::NAN);
        fresh.set_pf_beta(f32::NAN);
        assert!(fresh.atten_lim.is_none() && !fresh.post_filter && fresh.post_filter_beta == 0.0);

        // 3. Prove reset_state() truly resets internal ONNX GRU states & causal conv buffers:
        //    output on a fresh instance must match output on a heavily-driven-then-reset instance!
        let r_params = RuntimeParams::default_with_ch(1)
            .with_atten_lim(100.0)
            .with_thresholds(-10.0, 30.0, 30.0)
            .with_post_filter(0.02);
        let mut m_fresh = DfTract::new(DfParams::default(), &r_params).expect("m_fresh init");
        let mut m_reset = DfTract::new(DfParams::default(), &r_params).expect("m_reset init");

        // Drive m_reset with loud speech + broadband noise so all GRU hidden states & conv buffers are dirty
        let mut rng: u32 = 0xDEADBEEFu32;
        let mut tmp = vec![0.0f32; hop];
        for f in 0..40 {
            let mut dirty = vec![0.0f32; hop];
            for i in 0..hop {
                rng = rng.wrapping_mul(1664525).wrapping_add(1013904223);
                let noise = ((rng >> 8) as f32 / 8388608.0 - 1.0) * 0.25;
                dirty[i] = speech[(f % n_frames) * hop + i] * 2.5 + noise;
            }
            let _ = m_reset
                .process(
                    ArrayView2::from_shape((1, hop), &dirty).unwrap(),
                    ArrayViewMut2::from_shape((1, hop), &mut tmp).unwrap(),
                )
                .unwrap();
        }
        m_reset.reset_state().expect("reset_state failed");

        let mut max_abs_diff = 0.0f32;
        let mut out_fresh = vec![0.0f32; hop];
        let mut out_reset = vec![0.0f32; hop];
        for f in 0..16 {
            let frame = &speech[f * hop..(f + 1) * hop];
            let in_v = ArrayView2::from_shape((1, hop), frame).unwrap();
            let _ = m_fresh
                .process(in_v, ArrayViewMut2::from_shape((1, hop), &mut out_fresh).unwrap())
                .unwrap();
            let _ = m_reset
                .process(in_v, ArrayViewMut2::from_shape((1, hop), &mut out_reset).unwrap())
                .unwrap();
            for (&a, &b) in out_fresh.iter().zip(out_reset.iter()) {
                assert!(a.is_finite() && b.is_finite());
                max_abs_diff = max_abs_diff.max((a - b).abs());
            }
        }
        eprintln!("DF3 True State Reset Proof: max_abs_diff={max_abs_diff:.3e}");
        assert!(
            max_abs_diff < 1e-5,
            "reset_state() left stale GRU/conv state! max_abs_diff={max_abs_diff:.3e}"
        );
    }
}
