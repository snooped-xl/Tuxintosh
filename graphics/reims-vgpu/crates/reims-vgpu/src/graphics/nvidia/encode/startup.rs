//! Bound unstable quantizer transitions in the x86 AppleGVA controller.
//!
//! When the initial IDR is encoded at QP 51, AppleGVA can request QP 12
//! immediately afterwards. A single predicted picture can then exceed three
//! seconds of the starting bitrate. The next feedback sample comes too late
//! for a real-time sender. Only soften that transition in the Intel driver's
//! non-reordered H.264 wire mode. The same controller may ask for an unusually
//! expensive intra picture on a refresh. Limit those spikes only after
//! observing the startup signature. Feed back the actual encoded byte count.
use super::*;

#[derive(Default)]
pub(super) struct Opening {
    next: Option<u64>,
    recognized: bool,
    // Next display index and pictures since a guest-requested refresh.
    refresh: Option<(u64, u32)>,
    // A frame without new settings inherits the guest's request, never a
    // temporary value applied to the hardware on the preceding picture.
    pub(super) restore: Option<RgfxVideoEncodeSettings>,
}

impl Opening {
    // A failed encode can leave the hardware at a temporary QP. Only
    // cancel the transition, keeping the pending settings restoration.
    pub(super) fn abort(&mut self) {
        self.next = None;
        self.recognized = false;
        self.refresh = None;
    }

    pub(super) fn retry(&mut self, requested: Option<RgfxVideoEncodeSettings>) {
        self.abort();
        self.restore = requested;
    }

    pub(super) fn settings(
        &mut self,
        codec: u32,
        frame: &EncodeFrame,
        key: bool,
        previous: Option<&RgfxVideoEncodeSettings>,
    ) -> Option<RgfxVideoEncodeSettings> {
        if frame.in_place {
            self.abort();
        }
        let index = frame.frame_index;
        let next = self.next.take();
        let requested = frame.settings.or(self.restore.take());
        let refresh = self.refresh.take();
        // A refresh and its following pictures may reuse the last wire settings.
        let mut s = requested.or_else(|| {
            (self.recognized && (frame.force_keyframe || refresh.is_some()))
                .then(|| previous.copied())
                .flatten()
        })?;
        if codec != RGFX_VIDEO_CODEC_H264
            || frame.in_place
            || s.rate_control != RGFX_VIDEO_RATE_CQP
            || s.flags != 0
            || s.b_frames != 0
            || s.min_qp != 0
            || s.max_qp != 0
            || s.format != RGFX_VIDEO_FORMAT_NV12
            || s.key_frame_interval != u32::MAX
            || s.quality != 50
            || s.qp_i != s.qp_p
            || s.qp_b != s.qp_p
        {
            self.abort();
            return requested;
        }
        if key && index == 0 {
            self.abort();
            if s.qp_i == 51 {
                self.next = Some(1);
            }
            return requested;
        }
        let age = if key {
            // Let the controller choose every IDR. Do not touch host recovery
            // frames, or repeated startup requests while feedback settles.
            if !self.recognized || !frame.force_keyframe || !(12..28).contains(&s.qp_i) {
                return requested;
            }
            Some(0)
        } else if let Some((expected, age)) = refresh {
            if expected != index {
                return requested;
            }
            Some(age)
        } else {
            None
        };
        let floor = if let Some(age) = age {
            // Reducing just the IDR moves the spike to the following P
            // pictures. Release the bound one step every four pictures.
            if age < 63 {
                self.refresh = index.checked_add(1).map(|i| (i, age + 1));
            }
            28 - age / 4
        } else {
            if next != Some(index) || (index == 1 && s.qp_p != 12) {
                return requested;
            }
            // Arm refresh control only after the opening transition ends.
            if index > 6 || s.qp_p >= 29 - index as u32 {
                self.recognized = index > 1;
                return requested;
            }
            self.next = Some(index + 1);
            29 - index as u32
        };
        if s.qp_p >= floor || s.qp_p < 12 {
            return requested;
        }
        self.restore = Some(s);
        s.qp_i = floor;
        s.qp_p = floor;
        s.qp_b = floor;
        Some(s)
    }
}
