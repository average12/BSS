use std::ffi::c_float;
use std::panic::catch_unwind;

use ndarray::prelude::*;

use crate::tract::{DfParams, DfTract, ReduceMask, RuntimeParams};

pub struct BssDfState {
    m: DfTract,
}

/// Create a DeepFilterNet 3 streaming denoiser from the embedded 48 kHz ONNX model.
/// - `atten_lim_db`: max noise attenuation in dB (6..100; >= 100 disables attenuation cap).
/// - `post_filter_beta`: complex spectral post-filter strength (0.0 = off, 0.02..0.05 = strong concurrent-speech noise cleanup).
#[no_mangle]
pub extern "C" fn bss_df_create(atten_lim_db: c_float, post_filter_beta: c_float) -> *mut BssDfState {
    let res = catch_unwind(|| {
        let mut r_params = RuntimeParams::default_with_ch(1);
        r_params = r_params
            .with_atten_lim(atten_lim_db.clamp(0.0, 100.0))
            .with_thresholds(
                -10.0f32, // min_db_thresh: official DF3 default — skips both heavy decoders during non-speech silence (~70% lower idle CPU!)
                35.0f32,  // max_db_erb_thresh: keep 32-band ERB mask active even during loud close-mic speech
                28.0f32,  // max_db_df_thresh: keep 5-tap complex Deep Filter active on noisy speech, skip on ultra-clean >28dB SNR
            )
            .with_post_filter(post_filter_beta.clamp(0.0, 0.08))
            .with_mask_reduce(ReduceMask::MAX);

        let df_params = DfParams::default();
        let m = DfTract::new(df_params, &r_params).ok()?;
        Some(Box::into_raw(Box::new(BssDfState { m })))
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
    (*st).m.hop_size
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
    let state = &mut *st;
    state.m.set_atten_lim(atten_lim_db.clamp(0.0, 100.0));
    state.m.set_pf_beta(post_filter_beta.clamp(0.0, 0.08));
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
    let state = &mut *st;
    let hop = state.m.hop_size;
    let in_view = ArrayView2::from_shape_ptr((1, hop), input);
    let out_view = ArrayViewMut2::from_shape_ptr((1, hop), output);
    state.m.process(in_view, out_view).unwrap_or(0.0)
}

/// Free a DeepFilterNet 3 streaming state.
#[no_mangle]
pub unsafe extern "C" fn bss_df_free(st: *mut BssDfState) {
    if !st.is_null() {
        drop(Box::from_raw(st));
    }
}
