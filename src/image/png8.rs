// SPDX-License-Identifier: GPL-3.0-or-later
//! Banded decoding for ordinary, non-interlaced RGB8 and RGBA8 images.
//! The caller already ran the PNG header and size checks. The only output
//! besides the destination is a bounded band of filtered rows.
use zlib_rs::{crc32::crc32, Inflate, InflateFlush, Status};

const BAND: usize = 256 << 10;
const IEND: &[u8] = b"\0\0\0\0IEND\xae\x42\x60\x82";

pub(super) fn eligible(bytes: &[u8], pixels: usize) -> bool {
    (16 << 10..=64 << 20).contains(&pixels)
        && bytes.len() <= 16 << 20
        && matches!(bytes.get(24..29), Some([8, 2 | 6, 0, 0, 0]))
        && matches!(
            bytes.get(37..41),
            Some(b"IDAT" | b"gAMA" | b"sRGB" | b"cHRM" | b"pHYs")
        )
}

fn chunk<'a>(bytes: &mut &'a [u8], expected: &[u8; 4]) -> Option<&'a [u8]> {
    let len = u32::from_be_bytes(bytes.get(..4)?.try_into().ok()?) as usize;
    let stop = len.checked_add(8)?;
    let kind_and_data = bytes.get(4..stop)?;
    let (kind, data) = kind_and_data.split_at_checked(4)?;
    let (crc, tail) = bytes.get(stop..)?.split_first_chunk::<4>()?;
    if kind != expected || crc32(0, kind_and_data) != u32::from_be_bytes(*crc) {
        return None;
    }
    *bytes = tail;
    Some(data)
}

pub(super) fn decode(bytes: &[u8], width: u32, out: &mut [u8]) -> Option<()> {
    let mut chunks = bytes.strip_prefix(b"\x89PNG\r\n\x1a\n")?;
    let header = chunk(&mut chunks, b"IHDR")?;
    if header.len() != 13 || !(1..=8192).contains(&width) {
        return None;
    }
    let height = u32::from_be_bytes(header[4..8].try_into().ok()?);
    if header[..4] != width.to_be_bytes()
        || !(1..=8192).contains(&height)
        || out.len() != width as usize * height as usize * 4
    {
        return None;
    }
    // read_info already checked the metadata. Only accept bounded chunks
    // which do not change samples. tRNS, palettes, animation and all other
    // layouts keep the standard decoder and its exact error handling.
    for _ in 0..4 {
        let kind: &[u8; 4] = chunks.get(4..8)?.try_into().ok()?;
        let len = match kind {
            b"gAMA" => 4,
            b"cHRM" => 32,
            b"sRGB" => 1,
            b"pHYs" => 9,
            b"IDAT" => break,
            _ => return None,
        };
        if chunk(&mut chunks, kind)?.len() != len {
            return None;
        }
    }
    match &header[8..] {
        [8, 2, 0, 0, 0] => bands::<3>(chunks, width as usize, height, out),
        [8, 6, 0, 0, 0] => bands::<4>(chunks, width as usize, height, out),
        _ => None,
    }
}
fn bands<const N: usize>(
    mut chunks: &[u8],
    width: usize,
    height: u32,
    out: &mut [u8],
) -> Option<()> {
    let row = width * N;
    let stride = row + 1;
    let mut rows = vec![0u8; stride * (BAND / stride).min(height as usize)];
    let mut first = vec![0u8; row];
    let mut rgb = if N == 3 { vec![0u8; row] } else { Vec::new() };
    let mut filled = 0;
    let mut written = 0;
    let mut stream = Inflate::new(true, 15);
    for _ in 0..4096 {
        let mut data = chunk(&mut chunks, b"IDAT")?;
        while !data.is_empty() {
            let (i, o) = (stream.total_in(), stream.total_out());
            let status = stream
                .decompress(data, &mut rows[filled..], InflateFlush::NoFlush)
                .ok()?;
            let used = (stream.total_in() - i) as usize;
            let made = (stream.total_out() - o) as usize;
            if used == 0 && made == 0 {
                return None;
            }
            data = data.get(used..)?;
            filled += made;
            if filled == rows.len() || status == Status::StreamEnd {
                if !filled.is_multiple_of(stride) {
                    return None;
                }
                for line in rows[..filled].chunks_exact(stride) {
                    let (prev, rest) = out.split_at_mut(written);
                    let dst = rest.get_mut(..width * 4)?;
                    if N == 3 {
                        reconstruct::<3>(line[0], &line[1..], &first, &mut rgb)?;
                        for (rgba, &[r, g, b]) in dst
                            .as_chunks_mut::<4>()
                            .0
                            .iter_mut()
                            .zip(rgb.as_chunks::<3>().0)
                        {
                            *rgba = [r, g, b, 255];
                        }
                        std::mem::swap(&mut first, &mut rgb);
                    } else {
                        let above = if prev.is_empty() {
                            &first[..]
                        } else {
                            &prev[written - row..]
                        };
                        reconstruct::<4>(line[0], &line[1..], above, dst)?;
                    }
                    written += width * 4;
                }
                filled = 0;
            }
            if status == Status::StreamEnd {
                return (data.is_empty()
                    && chunks == IEND
                    && written == out.len()
                    && stream.total_out() == stride as u64 * u64::from(height))
                .then_some(());
            }
        }
    }
    None
}

// Let lo and hi be the two neighbours in sorted order. The two one-third
// boundaries in the Paeth distance test are exact integer comparisons.
// On the boundary a side neighbour wins over the diagonal, as in PNG.
#[inline(always)]
fn paeth(left: u8, above: u8, diagonal: u8) -> u8 {
    let lo = left.min(above);
    let hi = left.max(above);
    let t = 3 * i16::from(diagonal) - i16::from(left) - i16::from(above);
    if t <= i16::from(lo) {
        hi
    } else if t >= i16::from(hi) {
        lo
    } else {
        diagonal
    }
}

#[inline]
fn reconstruct<const N: usize>(filter: u8, src: &[u8], above: &[u8], dst: &mut [u8]) -> Option<()> {
    match filter {
        0 => dst.copy_from_slice(src),
        1 => {
            let mut left = [0u8; N];
            for (d, x) in dst
                .as_chunks_mut::<N>()
                .0
                .iter_mut()
                .zip(src.as_chunks::<N>().0)
            {
                for c in 0..N {
                    left[c] = x[c].wrapping_add(left[c]);
                }
                *d = left;
            }
        }
        2 => {
            for ((d, x), y) in dst.iter_mut().zip(src).zip(above) {
                *d = x.wrapping_add(*y);
            }
        }
        3 => dependent::<N, false>(src, above, dst),
        4 => dependent::<N, true>(src, above, dst),
        _ => return None,
    }
    Some(())
}

#[inline]
fn dependent<const N: usize, const PAETH: bool>(src: &[u8], above: &[u8], dst: &mut [u8]) {
    let mut left = [0u8; N];
    let mut diagonal = [0u8; N];
    for ((d, x), y) in dst
        .as_chunks_mut::<N>()
        .0
        .iter_mut()
        .zip(src.as_chunks::<N>().0)
        .zip(above.as_chunks::<N>().0)
    {
        for c in 0..N {
            let p = if PAETH {
                paeth(left[c], y[c], diagonal[c])
            } else {
                (left[c] & y[c]) + ((left[c] ^ y[c]) >> 1)
            };
            left[c] = x[c].wrapping_add(p);
        }
        diagonal = *y;
        *d = left;
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    use png::FilterType;

    fn oracle(a: u8, b: u8, c: u8) -> u8 {
        let p = i32::from(a) + i32::from(b) - i32::from(c);
        let da = (p - i32::from(a)).abs();
        let db = (p - i32::from(b)).abs();
        let dc = (p - i32::from(c)).abs();
        if da <= db && da <= dc {
            a
        } else if db <= dc {
            b
        } else {
            c
        }
    }

    #[test]
    fn paeth_all_byte_triples_including_ties() {
        for a in 0..=255u8 {
            for b in 0..=255u8 {
                for c in 0..=255u8 {
                    assert_eq!(paeth(a, b, c), oracle(a, b, c), "{a} {b} {c}");
                }
            }
        }
    }

    fn encode(w: u32, h: u32, filter: FilterType) -> (Vec<u8>, Vec<u8>) {
        let mut encoded = vec![];
        let rgba: Vec<u8> = (0..w * h * 4)
            .map(|n| {
                let x = n.wrapping_mul(0x43a6_70db);
                match n & 7 {
                    3 => 0,
                    7 => ((n / 43) & 255) as u8,
                    _ => ((x >> 7) ^ (n / 101)) as u8,
                }
            })
            .collect();
        {
            let mut encoder = png::Encoder::new(&mut encoded, w, h);
            encoder.set_color(png::ColorType::Rgba);
            encoder.set_filter(filter);
            encoder
                .write_header()
                .unwrap()
                .write_image_data(&rgba)
                .unwrap();
        }
        (encoded, rgba)
    }
    fn push_chunk(dst: &mut Vec<u8>, name: &[u8; 4], data: &[u8]) {
        dst.extend_from_slice(&(data.len() as u32).to_be_bytes());
        let start = dst.len();
        dst.extend_from_slice(name);
        dst.extend_from_slice(data);
        let crc = crc32(0, &dst[start..]);
        dst.extend_from_slice(&crc.to_be_bytes());
    }
    fn repartition(src: &[u8], fragment: usize, extra: &[u8]) -> Vec<u8> {
        let mut idat = Vec::new();
        let mut tail = &src[33..];
        while tail != IEND {
            idat.extend_from_slice(chunk(&mut tail, b"IDAT").unwrap());
        }
        idat.extend_from_slice(extra);
        let mut split = src[..33].to_vec();
        for piece in idat.chunks(fragment) {
            push_chunk(&mut split, b"IDAT", piece);
        }
        split.extend_from_slice(IEND);
        split
    }
    #[test]
    fn bands_byte_exact_for_all_filters_and_non_aligned_chunks() {
        use png::FilterType::*;
        for filter in [NoFilter, Sub, Up, Avg, Paeth] {
            for (w, h) in [(1, 1), (3, 29), (499, 293), (8192, 17)] {
                let (input, expected) = encode(w, h, filter);
                for piece in [319, 8192] {
                    let bytes = repartition(&input, piece, &[]);
                    let mut buf = vec![97; expected.len()];
                    decode(&bytes, w, &mut buf).unwrap();
                    assert_eq!(buf, expected);
                    assert_eq!(
                        super::super::decode(&bytes).unwrap().rgba.as_ref(),
                        expected
                    );
                }
            }
        }
    }
    #[test]
    fn corrupt_stream_limits_and_ancillary_chunks_do_not_bypass_png() {
        let (b, rgba) = encode(513, 257, FilterType::Paeth);
        let mut buf = vec![0; rgba.len()];
        assert!(eligible(&b, buf.len()));
        assert!(super::super::parse_limited(&b, rgba.len() - 1).is_err());
        for index in [29, 42, b.len() - 13, b.len() - 1] {
            let mut bad = b.clone();
            bad[index] ^= 1;
            assert!(decode(&bad, 513, &mut buf).is_none());
        }
        for cut in [0, 1, 8, 33, 41, b.len() / 2, b.len() - 1] {
            assert!(decode(&b[..cut], 513, &mut buf).is_none());
        }
        assert!(decode(&repartition(&b, 8192, &[0]), 513, &mut buf).is_none());
        assert!(decode(&b, 513, &mut buf[..rgba.len() - 4]).is_none());
        assert!(decode(&b, 512, &mut buf).is_none());
        let mut text = b[..33].to_vec();
        push_chunk(&mut text, b"tEXt", b"Key\0Value");
        text.extend_from_slice(&b[33..]);
        assert!(!eligible(&text, buf.len()));
        assert_eq!(super::super::decode(&text).unwrap().rgba.as_ref(), rgba);
        let mut bad = b.clone();
        bad[45] ^= 2;
        assert!(super::super::decode(&bad).is_err());
        assert!(reconstruct::<4>(5, &[0; 4], &[0; 4], &mut [0; 4]).is_none());
    }

    #[test]
    fn rgb_menu_images_preserve_filtering_metadata_and_transparency() {
        for filter in [
            FilterType::NoFilter,
            FilterType::Sub,
            FilterType::Up,
            FilterType::Avg,
            FilterType::Paeth,
        ] {
            let (w, h) = (521, 179);
            let input: Vec<_> = (0..w * h * 3).map(|x| (x * 53 + x / 117) as u8).collect();
            let mut png = Vec::new();
            {
                let mut encoder = png::Encoder::new(&mut png, w, h);
                encoder.set_color(png::ColorType::Rgb);
                encoder.set_filter(filter);
                encoder
                    .write_header()
                    .unwrap()
                    .write_image_data(&input)
                    .unwrap();
            }
            let mut with_meta = png[..33].to_vec();
            push_chunk(&mut with_meta, b"gAMA", &45455u32.to_be_bytes());
            push_chunk(&mut with_meta, b"pHYs", &[0, 0, 0, 72, 0, 0, 0, 72, 1]);
            with_meta.extend_from_slice(&png[33..]);
            let expected: Vec<_> = input
                .as_chunks::<3>()
                .0
                .iter()
                .flat_map(|&[r, g, b]| [r, g, b, 255])
                .collect();
            for source in [&png, &with_meta] {
                let mut buf = vec![19; expected.len()];
                assert!(eligible(source, buf.len()));
                decode(source, w, &mut buf).unwrap();
                assert_eq!(buf, expected);
                assert_eq!(&*super::super::decode(source).unwrap().rgba, expected);
            }
            let mut transparent = with_meta[..49].to_vec();
            push_chunk(
                &mut transparent,
                b"tRNS",
                &[0, input[0], 0, input[1], 0, input[2]],
            );
            transparent.extend_from_slice(&with_meta[49..]);
            let mut buf = vec![0; expected.len()];
            assert!(decode(&transparent, w, &mut buf).is_none());
            assert_eq!(super::super::decode(&transparent).unwrap().rgba[3], 0);
        }
    }
    #[test]
    fn palette_trns_and_gray_masks_use_standard_decoder() {
        for palette in [true, false] {
            let mut data = Vec::new();
            {
                let mut e = png::Encoder::new(&mut data, 512, 256);
                if palette {
                    e.set_color(png::ColorType::Indexed);
                    e.set_palette(vec![7, 148, 25, 15, 47, 170]);
                    e.set_trns(vec![0, 144]);
                } else {
                    e.set_color(png::ColorType::Grayscale);
                }
                let src = [0, 1].repeat(512 * 128);
                e.write_header().unwrap().write_image_data(&src).unwrap();
            }
            assert!(!eligible(&data, 512 * 256 * 4));
            let mut im = super::super::parse(&data).unwrap();
            assert_eq!(im.gray8, !palette);
            if palette {
                assert_eq!(&im.main.rgba[..8], &[7, 148, 25, 0, 15, 47, 170, 144]);
            } else {
                assert_eq!(&im.main.rgba[..8], &[0, 0, 0, 255, 1, 1, 1, 255]);
                assert_eq!(&im.as_mask().rgba[..8], &[0, 0, 0, 0, 1, 1, 1, 1]);
            }
        }
    }
}
