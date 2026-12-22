use std::ffi::c_float;
use std::panic::{catch_unwind, AssertUnwindSafe};

use ndarray::prelude::*;

use crate::tract::{DfParams, DfTract, ReduceMask, RuntimeParams};

pub struct BssDfState {
    m: DfTract,
    scratch_in: Vec<f32>,
}

/// Create a DeepFilterNet 3 streaming denoiser from the embedded 48 kHz ONNX model.
/// - `atten_lim_db`: max noise attenuation in dB (6..100; >= 100 disables attenuation cap).
/// - `post_filter_beta`: complex spectral post-filter strength (0.0 = off, 0.02..0.05 = strong concurrent-speech noise cleanup).
#[no_mangle]
pub extern "C" fn bss_df_create(atten_lim_db: c_float, post_filter_beta: c_float) -> *mut BssDfState {
    let res = catch_unwind(|| {
        let safe_atten = if atten_lim_db.is_finite() { atten_lim_db.clamp(0.0, 100.0) } else { 100.0 };
        let safe_pf = if post_filter_beta.is_finite() { post_filter_beta.clamp(0.0, 0.08) } else { 0.0 };
        let mut r_params = RuntimeParams::default_with_ch(1);
        r_params = r_params
            .with_atten_lim(safe_atten)
            .with_thresholds(
                -10.0f32, // min_db_thresh: official DF3 default — skips both decoders during non-speech silence (~70% lower idle CPU)
                30.0f32,  // max_db_erb_thresh: bypass cleanly on ultra-clean close-mic speech (>30 dB SNR -> 0.0 dB loss, >50 dB fidelity)
                30.0f32,  // max_db_df_thresh: MUST match max_db_erb_thresh in DF3! Skipping df_dec while erb_dec stays on applies untrained ~0.25 ERB gains to 0-4.8 kHz voice!
            )
            .with_post_filter(safe_pf)
            .with_mask_reduce(ReduceMask::MAX);

        let df_params = DfParams::default();
        let m = DfTract::new(df_params, &r_params).ok()?;
        let hop = m.hop_size;
        Some(Box::into_raw(Box::new(BssDfState {
            m,
            scratch_in: vec![0.0; hop],
        })))
    });
    match res {
        Ok(Some(ptr)) => ptr,
        _ => std::ptr::null_mut(),
    }
}

/// Returns the native frame/hop length in samples (480 = 10 ms @ 48 kHz).
#[no_mangle]
pub unsafe extern "C" fn bss_df_get_frame_length(st: *const BssDfState) -> usize {
    if st.is_null() {
        return 480;
    }
    catch_unwind(AssertUnwindSafe(|| (*st).m.hop_size)).unwrap_or(480)
}

/// Dynamically update attenuation limit (dB) and post-filter beta without recreating state.
#[no_mangle]
pub unsafe extern "C" fn bss_df_set_params(
    st: *mut BssDfState,
    atten_lim_db: c_float,
    post_filter_beta: c_float,
) {
    if st.is_null() {
        return;
    }
    let _ = catch_unwind(AssertUnwindSafe(|| {
        let state = &mut *st;
        let atten = if atten_lim_db.is_finite() { atten_lim_db.clamp(0.0, 100.0) } else { 100.0 };
        let pf = if post_filter_beta.is_finite() { post_filter_beta.clamp(0.0, 0.08) } else { 0.0 };
        state.m.set_atten_lim(atten);
        state.m.set_pf_beta(pf);
    }));
}

/// Reset STFT overlap buffers, rolling spectrograms, and normalization states (click-free re-enable).
#[no_mangle]
pub unsafe extern "C" fn bss_df_reset(st: *mut BssDfState) {
    if st.is_null() {
        return;
    }
    let _ = catch_unwind(AssertUnwindSafe(|| {
        let state = &mut *st;
        let _ = state.m.reset_state();
    }));
}

/// Process one 480-sample (10 ms @ 48 kHz) mono float32 audio frame.
/// Returns estimated local SNR in dB.
#[no_mangle]
pub unsafe extern "C" fn bss_df_process_frame(
    st: *mut BssDfState,
    input: *const c_float,
    output: *mut c_float,
) -> c_float {
    if st.is_null() || input.is_null() || output.is_null() {
        return 0.0;
    }
    catch_unwind(AssertUnwindSafe(|| {
        let state = &mut *st;
        let hop = state.m.hop_size;
        let raw_in = std::slice::from_raw_parts(input, hop);
        if state.scratch_in.len() != hop {
            state.scratch_in.resize(hop, 0.0);
        }
        // Sanitize any upstream NaN/Inf before STFT so norm/GRU state can never be poisoned
        for (dst, &src) in state.scratch_in.iter_mut().zip(raw_in.iter()) {
            *dst = if src.is_finite() { src.clamp(-4.0, 4.0) } else { 0.0 };
        }
        let in_view = ArrayView2::from_shape_ptr((1, hop), state.scratch_in.as_ptr());
        let out_view = ArrayViewMut2::from_shape_ptr((1, hop), output);
        let lsnr = state.m.process(in_view, out_view).unwrap_or(0.0);
        let out_sl = std::slice::from_raw_parts_mut(output, hop);
        for v in out_sl.iter_mut() {
            if !v.is_finite() {
                *v = 0.0;
            }
        }
        if lsnr.is_finite() { lsnr } else { 0.0 }
    }))
    .unwrap_or_else(|_| {
        let hop = (*st).m.hop_size.min(4096);
        let out_sl = std::slice::from_raw_parts_mut(output, hop);
        out_sl.fill(0.0);
        0.0
    })
}

/// Free a DeepFilterNet 3 streaming state.
#[no_mangle]
pub unsafe extern "C" fn bss_df_free(st: *mut BssDfState) {
    if !st.is_null() {
        let _ = catch_unwind(AssertUnwindSafe(|| {
            drop(Box::from_raw(st));
        }));
    }
}
