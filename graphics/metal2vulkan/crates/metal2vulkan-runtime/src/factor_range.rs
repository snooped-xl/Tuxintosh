//! Check precisely the words addressed by a direct patch draw. The control shader sums
//! per-patch and per-instance byte offsets in 32 bits, then adds the 64-bit binding.

use crate::error::DrawKind;
use metal2vulkan::metal::TessellationFactorStepFunction as Step;
use metal2vulkan::pipeline::PatchDomain;

/// Patch shape, addressing step, and whether the constant record is scaled.
pub(crate) type Layout = (PatchDomain, Step, bool);

/// Bytes relative to the binding for the first and last records reached along one axis.
/// An unused axis contributes zero regardless of the index supplied by the draw.
fn axis([start, count]: [u32; 2], stride: u32) -> Option<[u32; 2]> {
    if stride == 0 {
        return Some([0, 0]);
    }
    let last = start.checked_add(count.checked_sub(1)?)?;
    Some([start.checked_mul(stride)?, last.checked_mul(stride)?])
}

/// Check a direct draw against the logical buffer. Guarded instance and scaled constant steps read
/// 16-bit factors, while the other steps unpack factors from complete aligned 32-bit words.
pub(crate) fn direct(
    (domain, step, scaled): Layout,
    [address, length, offset, stride]: [u64; 4],
    patches: [u32; 2],
    instances: [u32; 2],
) -> Result<(), DrawKind> {
    if patches[1] == 0 || instances[1] == 0 {
        return Ok(());
    }
    let range = DrawKind::TessellationFactorRange;
    let bytes: u32 = match domain {
        PatchDomain::Triangle => 8,
        PatchDomain::Quad => 12,
        _ => return Err(range),
    };
    let (per_patch, per_instance) = match step {
        Step::Constant => (false, false),
        Step::PerPatch => (true, false),
        Step::PerInstance => (false, true),
        Step::PerPatchAndPerInstance => (true, true),
        _ => return Err(range),
    };
    let instance_stride = if per_instance {
        let stride = u32::try_from(stride).map_err(|_| DrawKind::TessellationFactorStride)?;
        if !stride.is_multiple_of(2) {
            return Err(DrawKind::TessellationFactorStride);
        }
        stride
    } else {
        0
    };
    let [p0, p1] = axis(patches, if per_patch { bytes } else { 0 }).ok_or(range)?;
    let [i0, i1] = axis(instances, instance_stride).ok_or(range)?;
    let first = p0.checked_add(i0).ok_or(range)?;
    let last = p1.checked_add(i1).ok_or(range)?;
    let base = address.checked_add(offset).ok_or(range)?;
    let start = base.checked_add(u64::from(first)).ok_or(range)?;
    let end = base
        .checked_add(u64::from(last) + u64::from(bytes))
        .ok_or(range)?;
    let (low, high) = if per_instance || (scaled && step == Step::Constant) {
        (start, end)
    } else {
        (start & !3, end.checked_next_multiple_of(4).ok_or(range)?)
    };
    if !start.is_multiple_of(2)
        || low < address
        || high > address.checked_add(length).ok_or(range)?
    {
        return Err(range);
    }
    Ok(())
}

#[cfg(test)]
mod tests {
    use super::{direct, DrawKind, PatchDomain::*, Step::*};

    #[test]
    fn factor_span_uses_the_last_active_record_not_the_padded_stride() {
        let quad = (Quad, PerPatchAndPerInstance, false);
        let short = Err(DrawKind::TessellationFactorRange);
        // Base 1, two instances. Last starts at 48 + 2*144 + (2+1)*12. No trailing stride.
        assert_eq!(direct(quad, [256, 384, 48, 144], [2, 2], [1, 2]), Ok(()));
        assert_eq!(direct(quad, [256, 383, 48, 144], [2, 2], [1, 2]), short);
        // Existing 36-byte quad control: only one patch of the second instance is reached.
        assert_eq!(direct(quad, [256, 36, 0, 24], [0, 1], [1, 1]), Ok(()));
        for stride in [48, 144] {
            assert_eq!(direct(quad, [256, 768, 48, stride], [0, 2], [1, 2]), Ok(()));
        }
    }

    #[test]
    fn factor_span_honors_constant_broadcast_and_unread_axes() {
        let max = u32::MAX;
        let offset = [256, 16, 8, u64::MAX];
        assert_eq!(
            direct((Triangle, Constant, false), offset, [max, 2], [max, 2]),
            Ok(())
        );
        assert_eq!(
            direct((Triangle, PerPatch, false), offset, [0, 1], [max, 2]),
            Ok(())
        );
        let only = (Triangle, PerInstance, false);
        assert_eq!(direct(only, [256, 16, 0, 8], [max, 2], [1, 1]), Ok(()));
        assert_eq!(direct(only, [256, 8, 0, 0], [0, 2], [17, 7]), Ok(()));
        assert_eq!(
            direct(only, [256, 8, 0, 8], [0, 1], [1, 1]),
            Err(DrawKind::TessellationFactorRange)
        );
        for zero in [[0, 0], [max, 0]] {
            assert_eq!(direct(only, [u64::MAX; 4], zero, [max, 2]), Ok(()));
            assert_eq!(direct(only, [u64::MAX; 4], [max, 2], zero), Ok(()));
        }
    }

    #[test]
    fn factor_span_rejects_word_overhang_and_unrepresentable_stride() {
        let t = (Triangle, PerInstance, false);
        let bad = Err(DrawKind::TessellationFactorRange);
        let inspect = |buffer| direct(t, buffer, [0, 1], [1, 1]);
        assert_eq!(inspect([256, 12, 0, 2]), Ok(()));
        assert_eq!(inspect([256, 10, 0, 2]), Ok(()));
        assert_eq!(inspect([256, 9, 0, 2]), bad);
        assert_eq!(inspect([258, 8, 0, 0]), Ok(()));
        assert_eq!(inspect([258, 7, 0, 0]), bad);
        let quad = (Quad, PerPatchAndPerInstance, false);
        assert_eq!(direct(quad, [256, 38, 2, 12], [1, 1], [1, 1]), Ok(()));
        assert_eq!(direct(quad, [256, 37, 2, 12], [1, 1], [1, 1]), bad);
        for step in [Constant, PerPatch] {
            let t = (Triangle, step, false);
            assert_eq!(direct(t, [256, 10, 2, 0], [0, 1], [1, 1]), bad);
            assert_eq!(direct(t, [258, 8, 0, 0], [0, 1], [1, 1]), bad);
            assert_eq!(direct(t, [256, 12, 2, 0], [0, 1], [1, 1]), Ok(()));
        }
        assert_eq!(inspect([258, 10, 0, 2]), Ok(()));
        assert_eq!(inspect([256, 32, 1, 2]), bad);
        assert_eq!(
            inspect([256, 64, 0, 7]),
            Err(DrawKind::TessellationFactorStride)
        );
        assert_eq!(
            inspect([256, 64, 0, 1 << 32]),
            Err(DrawKind::TessellationFactorStride)
        );
    }

    #[test]
    fn factor_span_scaled_constant_takes_one_exact_record_and_never_a_stride() {
        let bad = Err(DrawKind::TessellationFactorRange);
        for (domain, size) in [(Triangle, 8u64), (Quad, 12u64)] {
            let inspect = |length| direct(
                (domain, Constant, true), [256, length, 2, u64::MAX],
                [u32::MAX, 4], [u32::MAX, 3],
            );
            assert_eq!(inspect(size + 2), Ok(()));
            assert_eq!(inspect(size + 1), bad);
            assert_eq!(direct((domain, Constant, true), [u64::MAX; 4], [0, 0], [0, 1]), Ok(()));
        }
    }

    #[test]
    fn factor_span_rejects_index_multiply_sum_and_address_wrap() {
        let both = (Triangle, PerPatchAndPerInstance, false);
        let big = [256, 1 << 34, 0, 8];
        let bad = Err(DrawKind::TessellationFactorRange);
        let one = [0, 1];
        let end = [u32::MAX, 2];
        assert_eq!(direct(both, big, end, one), bad);
        assert_eq!(direct(both, big, one, end), bad);
        assert_eq!(direct(both, big, [1 << 29, 1], one), bad);
        assert_eq!(direct(both, big, one, [1 << 29, 1]), bad);
        assert_eq!(direct(both, big, [1 << 28, 1], [1 << 28, 1]), bad);
        assert_eq!(direct(both, big, [(1 << 29) - 1, 1], one), Ok(()));
        assert_eq!(direct(both, [256, 64, u64::MAX - 1, 8], one, one), bad);
        assert_eq!(direct(both, [u64::MAX - 15, 16, 0, 8], one, one), bad);
        assert_eq!(direct(both, [u64::MAX - 15, 15, 8, 8], one, one), bad);
    }
}
