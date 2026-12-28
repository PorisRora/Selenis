// SPDX-License-Identifier: GPL-3.0-or-later
//! Convert one 4:2:0 picture and its matching luma mask into straight RGBA.
//! Chroma rounding is signed 16.16, with ties toward positive infinity.
use super::Result;

pub(super) fn paint(
    src: &[u8],
    alpha: Option<&[u8]>,
    width: usize,
    height: usize,
    out: &mut [u8],
) -> Result<()> {
    if !(1..=4096).contains(&width) || !(1..=4096).contains(&height) {
        return Err("invalid Theora dimensions".into());
    }
    let pixels = width * height;
    let stride = width.div_ceil(2);
    let plane = stride * height.div_ceil(2);
    if src.len() != pixels + plane * 2
        || out.len() != 4 * pixels
        || alpha.is_some_and(|a| a.len() != pixels)
    {
        return Err("invalid Theora YUV420 planes".into());
    }
    let (luma, chroma) = src.split_at(pixels);
    let (cb, cr) = chroma.split_at(plane);
    for row in (0..height).step_by(2) {
        let rows = 2.min(height - row);
        let span = row * width..(row + rows) * width;
        let y = &luma[span.clone()];
        let a = alpha.map(|m| &m[span.clone()]);
        let uv = row / 2 * stride..(row / 2 + 1) * stride;
        let (u, v) = (&cb[uv.clone()], &cr[uv]);
        let dst = &mut out[span.start * 4..span.end * 4];
        #[cfg(all(target_arch = "aarch64", target_feature = "neon"))]
        let first = {
            // SAFETY: both possible rows are bounded by span. Each iteration
            // processes 16 luma bytes and 8 chroma bytes, without reading tails.
            unsafe { stripes(y, u, v, a, width, rows, dst) };
            width / 16 * 8
        };
        #[cfg(not(all(target_arch = "aarch64", target_feature = "neon")))]
        let first = 0;
        for cell in first..stride {
            let u = i32::from(u[cell]) - 128;
            let v = i32::from(v[cell]) - 128;
            let q = |n: i32| (n + 32768) >> 16;
            let (dr, dg, db) = (q(91881 * v), q(-22553 * u - 46802 * v), q(116130 * u));
            for dy in 0..rows {
                for x in cell * 2..width.min(cell * 2 + 2) {
                    let i = dy * width + x;
                    let yy = i32::from(y[i]);
                    dst[4 * i..4 * i + 4].copy_from_slice(&[
                        (yy + dr).clamp(0, 255) as u8,
                        (yy + dg).clamp(0, 255) as u8,
                        (yy + db).clamp(0, 255) as u8,
                        a.map_or(255, |m| m[i]),
                    ]);
                }
            }
        }
    }
    Ok(())
}

#[cfg(all(target_arch = "aarch64", target_feature = "neon"))]
unsafe fn stripes(
    y: &[u8],
    u: &[u8],
    v: &[u8],
    mask: Option<&[u8]>,
    width: usize,
    rows: usize,
    dst: &mut [u8],
) {
    use std::arch::aarch64::*;
    // SAFETY: caller has validated the three planes, optional mask and output
    // for the entire row pair. No vector spans the right or bottom boundary.
    unsafe {
        for block in 0..width / 16 {
            let x = block * 16;
            let load = |p: &[u8]| {
                vsubq_s16(
                    vreinterpretq_s16_u16(vmovl_u8(vld1_u8(p.as_ptr().add(x / 2)))),
                    vdupq_n_s16(128),
                )
            };
            let u = load(u);
            let v = load(v);
            let ul = vmovl_s16(vget_low_s16(u));
            let uh = vmovl_high_s16(u);
            let vl = vmovl_s16(vget_low_s16(v));
            let vh = vmovl_high_s16(v);
            let dup = |lo, hi| {
                let d = vcombine_s16(vrshrn_n_s32::<16>(lo), vrshrn_n_s32::<16>(hi));
                (vzip1q_s16(d, d), vzip2q_s16(d, d))
            };
            let r = dup(vmulq_n_s32(vl, 91881), vmulq_n_s32(vh, 91881));
            let g = dup(
                vmlaq_n_s32(vmulq_n_s32(ul, -22553), vl, -46802),
                vmlaq_n_s32(vmulq_n_s32(uh, -22553), vh, -46802),
            );
            let b = dup(vmulq_n_s32(ul, 116130), vmulq_n_s32(uh, 116130));
            for row in 0..rows {
                let i = row * width + x;
                let luma = vld1q_u8(y.as_ptr().add(i));
                let lo = vreinterpretq_s16_u16(vmovl_u8(vget_low_u8(luma)));
                let hi = vreinterpretq_s16_u16(vmovl_high_u8(luma));
                let sat = |(l, h)| {
                    vcombine_u8(vqmovun_s16(vaddq_s16(lo, l)), vqmovun_s16(vaddq_s16(hi, h)))
                };
                let a = mask.map_or_else(|| vdupq_n_u8(255), |m| vld1q_u8(m.as_ptr().add(i)));
                vst4q_u8(
                    dst.as_mut_ptr().add(i * 4),
                    uint8x16x4_t(sat(r), sat(g), sat(b), a),
                );
            }
        }
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn masked_and_opaque_are_bit_exact_on_full_blocks_and_tails() {
        for (w, h) in [
            (1usize, 1usize),
            (3, 7),
            (15, 6),
            (16, 9),
            (17, 1),
            (65, 65),
            (1600, 9),
            (513, 513),
        ] {
            let n = w * h;
            let stride = w.div_ceil(2);
            let plane = stride * h.div_ceil(2);
            let mut src = vec![0; n + 2 * plane];
            for (i, y) in src[..n].iter_mut().enumerate() {
                *y = (i * 73 + i / 13) as u8;
            }
            for i in 0..plane {
                src[n + i] = i as u8;
                src[n + plane + i] = (i / 256) as u8;
            }
            let mask: Vec<u8> = (0..n).map(|i| (i * 17 + 23) as u8).collect();
            let mut actual = vec![97; 4 * n];
            for alpha in [Some(mask.as_slice()), None] {
                paint(&src, alpha, w, h, &mut actual).unwrap();
                for i in 0..n {
                    let j = n + (i / w / 2) * stride + (i % w) / 2;
                    let y = i32::from(src[i]);
                    let u = i32::from(src[j]) - 128;
                    let v = i32::from(src[j + plane]) - 128;
                    let channel = |a: i32| (y + ((a + 32768) >> 16)).clamp(0, 255) as u8;
                    assert_eq!(
                        &actual[4 * i..4 * i + 4],
                        &[
                            channel(91881 * v),
                            channel(-22553 * u - 46802 * v),
                            channel(116130 * u),
                            alpha.map_or(255, |a| a[i])
                        ]
                    );
                }
            }
            assert!(paint(&src, Some(&mask[..n - 1]), w, h, &mut actual).is_err());
            assert!(paint(&src, None, w, h, &mut actual[1..]).is_err());
        }
    }
}
