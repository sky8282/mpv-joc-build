//! Speaker 2.0 rendering of the reconstructed objects.
//!
//! The reference renders every layout through one geometry table; this port keeps
//! the arithmetic of that renderer and evaluates it for the 2.0 layout only (one
//! axis group from 0 to 32767, mode 1, floor attenuation -4.5 dB), which is what
//! the 2.0 entry of the table describes.  Object 0 of the kernel output is the
//! LFE, which a stereo layout does not carry.

use crate::oamd::{OamdState, OamdUpdate, OBJECTS};
use crate::{fail, ErrorKind, Result, FRAME_SAMPLES, OUTPUT_CHANNELS, SPEAKER_BLOCK_SAMPLES};

use std::f64::consts::PI;
const Q15_SCALE: f64 = 32768.0;
const Q15_MAX: f64 = 32767.0 / 32768.0;
const ATTENUATION_DB: f64 = -4.5;
const HEIGHT_FOLDDOWN_DB: f64 = -3.0;
const GAIN_SNAP_THRESHOLD: f64 = 1.0e-4;
const K_BLOCK: usize = SPEAKER_BLOCK_SAMPLES;
pub const MAX_SPEAKER_CHANNELS: usize = 16;

#[derive(Clone, Copy)]
pub struct SpeakerRow {
    pub y: f64,
    pub points: &'static [(f64, usize)],
}

#[derive(Clone, Copy)]
pub struct SpeakerLayout {
    pub name: &'static str,
    pub chmap: &'static str,
    pub channels: usize,
    pub lfe_channel: Option<usize>,
    pub floor_rows: &'static [SpeakerRow],
    pub height_rows: &'static [SpeakerRow],
    pub stereo_attenuation: bool,
}

static ROW_FRONT_2: &[(f64, usize)] = &[(0.0, 0), (Q15_MAX, 1)];
static ROW_FRONT_3: &[(f64, usize)] = &[(0.0, 0), (0.5, 2), (Q15_MAX, 1)];
static ROW_REAR_45: &[(f64, usize)] = &[(0.0, 4), (Q15_MAX, 5)];
static ROW_SIDE_67: &[(f64, usize)] = &[(0.0, 6), (Q15_MAX, 7)];
static ROW_WIDE_89: &[(f64, usize)] = &[(0.0, 8), (Q15_MAX, 9)];
static ROW_TOP_67: &[(f64, usize)] = &[(0.0, 6), (Q15_MAX, 7)];
static ROW_TOP_89: &[(f64, usize)] = &[(0.0, 8), (Q15_MAX, 9)];
static ROW_TOP_1011: &[(f64, usize)] = &[(0.0, 10), (Q15_MAX, 11)];
static ROW_TOP_1213: &[(f64, usize)] = &[(0.0, 12), (Q15_MAX, 13)];
static ROW_TOP_1415: &[(f64, usize)] = &[(0.0, 14), (Q15_MAX, 15)];

static FLOOR_2: &[SpeakerRow] = &[SpeakerRow { y: 0.0, points: ROW_FRONT_2 }];
static FLOOR_3: &[SpeakerRow] = &[SpeakerRow { y: 0.0, points: ROW_FRONT_3 }];
static FLOOR_5: &[SpeakerRow] = &[
    SpeakerRow { y: 0.0, points: ROW_FRONT_3 },
    SpeakerRow { y: Q15_MAX, points: ROW_REAR_45 },
];
static FLOOR_7: &[SpeakerRow] = &[
    SpeakerRow { y: 0.0, points: ROW_FRONT_3 },
    SpeakerRow { y: 0.5, points: ROW_SIDE_67 },
    SpeakerRow { y: Q15_MAX, points: ROW_REAR_45 },
];
static FLOOR_9: &[SpeakerRow] = &[
    SpeakerRow { y: 0.0, points: ROW_FRONT_3 },
    SpeakerRow { y: 0.25, points: ROW_WIDE_89 },
    SpeakerRow { y: 0.5, points: ROW_SIDE_67 },
    SpeakerRow { y: Q15_MAX, points: ROW_REAR_45 },
];

static HEIGHT_NONE: &[SpeakerRow] = &[];
static HEIGHT_512: &[SpeakerRow] = &[SpeakerRow { y: 0.5, points: ROW_TOP_67 }];
static HEIGHT_514: &[SpeakerRow] = &[
    SpeakerRow { y: 0.25, points: ROW_TOP_67 },
    SpeakerRow { y: 0.75, points: ROW_TOP_89 },
];
static HEIGHT_712: &[SpeakerRow] = &[SpeakerRow { y: 0.5, points: ROW_TOP_89 }];
static HEIGHT_714: &[SpeakerRow] = &[
    SpeakerRow { y: 0.25, points: ROW_TOP_89 },
    SpeakerRow { y: 0.75, points: ROW_TOP_1011 },
];
static HEIGHT_914: &[SpeakerRow] = &[
    SpeakerRow { y: 0.25, points: ROW_TOP_1011 },
    SpeakerRow { y: 0.75, points: ROW_TOP_1213 },
];
static HEIGHT_916: &[SpeakerRow] = &[
    SpeakerRow { y: 0.2, points: ROW_TOP_1011 },
    SpeakerRow { y: 0.5, points: ROW_TOP_1213 },
    SpeakerRow { y: 0.8, points: ROW_TOP_1415 },
];

static LAYOUT_2_0: SpeakerLayout = SpeakerLayout {
    name: "2.0",
    chmap: "fl-fr",
    channels: 2,
    lfe_channel: None,
    floor_rows: FLOOR_2,
    height_rows: HEIGHT_NONE,
    stereo_attenuation: true,
};
static LAYOUT_2_1: SpeakerLayout = SpeakerLayout {
    name: "2.1",
    chmap: "fl-fr-lfe",
    channels: 3,
    lfe_channel: Some(2),
    floor_rows: FLOOR_2,
    height_rows: HEIGHT_NONE,
    stereo_attenuation: true,
};
static LAYOUT_3_1: SpeakerLayout = SpeakerLayout {
    name: "3.1",
    chmap: "fl-fr-fc-lfe",
    channels: 4,
    lfe_channel: Some(3),
    floor_rows: FLOOR_3,
    height_rows: HEIGHT_NONE,
    stereo_attenuation: true,
};
static LAYOUT_5_1: SpeakerLayout = SpeakerLayout {
    name: "5.1",
    chmap: "5.1",
    channels: 6,
    lfe_channel: Some(3),
    floor_rows: FLOOR_5,
    height_rows: HEIGHT_NONE,
    stereo_attenuation: false,
};
static LAYOUT_5_1_SIDE: SpeakerLayout = SpeakerLayout {
    name: "5.1(side)",
    chmap: "5.1(side)",
    channels: 6,
    lfe_channel: Some(3),
    floor_rows: FLOOR_5,
    height_rows: HEIGHT_NONE,
    stereo_attenuation: false,
};
static LAYOUT_7_1: SpeakerLayout = SpeakerLayout {
    name: "7.1",
    chmap: "7.1",
    channels: 8,
    lfe_channel: Some(3),
    floor_rows: FLOOR_7,
    height_rows: HEIGHT_NONE,
    stereo_attenuation: false,
};
static LAYOUT_5_1_2: SpeakerLayout = SpeakerLayout {
    name: "5.1.2",
    chmap: "fl-fr-fc-lfe-bl-br-tfl-tfr",
    channels: 8,
    lfe_channel: Some(3),
    floor_rows: FLOOR_5,
    height_rows: HEIGHT_512,
    stereo_attenuation: false,
};
static LAYOUT_5_1_4: SpeakerLayout = SpeakerLayout {
    name: "5.1.4",
    chmap: "fl-fr-fc-lfe-bl-br-tfl-tfr-tbl-tbr",
    channels: 10,
    lfe_channel: Some(3),
    floor_rows: FLOOR_5,
    height_rows: HEIGHT_514,
    stereo_attenuation: false,
};
static LAYOUT_7_1_2: SpeakerLayout = SpeakerLayout {
    name: "7.1.2",
    chmap: "fl-fr-fc-lfe-bl-br-sl-sr-tfl-tfr",
    channels: 10,
    lfe_channel: Some(3),
    floor_rows: FLOOR_7,
    height_rows: HEIGHT_712,
    stereo_attenuation: false,
};
static LAYOUT_7_1_4: SpeakerLayout = SpeakerLayout {
    name: "7.1.4",
    chmap: "fl-fr-fc-lfe-bl-br-sl-sr-tfl-tfr-tbl-tbr",
    channels: 12,
    lfe_channel: Some(3),
    floor_rows: FLOOR_7,
    height_rows: HEIGHT_714,
    stereo_attenuation: false,
};
static LAYOUT_9_1_4: SpeakerLayout = SpeakerLayout {
    name: "9.1.4",
    chmap: "fl-fr-fc-lfe-bl-br-sl-sr-flc-frc-tfl-tfr-tbl-tbr",
    channels: 14,
    lfe_channel: Some(3),
    floor_rows: FLOOR_9,
    height_rows: HEIGHT_914,
    stereo_attenuation: false,
};
static LAYOUT_9_1_6: SpeakerLayout = SpeakerLayout {
    name: "9.1.6",
    chmap: "fl-fr-fc-lfe-bl-br-sl-sr-flc-frc-tfl-tfr-tsl-tsr-tbl-tbr",
    channels: 16,
    lfe_channel: Some(3),
    floor_rows: FLOOR_9,
    height_rows: HEIGHT_916,
    stereo_attenuation: false,
};

impl SpeakerLayout {
    pub fn default_20() -> &'static Self {
        &LAYOUT_2_0
    }

    pub fn parse(name: &str) -> Result<&'static Self> {
        let key = name.trim().to_ascii_lowercase();
        match key.as_str() {
            "" | "2.0" | "stereo" => Ok(&LAYOUT_2_0),
            "2.1" => Ok(&LAYOUT_2_1),
            "3.1" => Ok(&LAYOUT_3_1),
            "5.1" => Ok(&LAYOUT_5_1),
            "5.1(side)" | "5.1-side" => Ok(&LAYOUT_5_1_SIDE),
            "7.1" | "7.1(wide)" => Ok(&LAYOUT_7_1),
            "5.1.2" => Ok(&LAYOUT_5_1_2),
            "5.1.4" => Ok(&LAYOUT_5_1_4),
            "7.1.2" => Ok(&LAYOUT_7_1_2),
            "7.1.4" => Ok(&LAYOUT_7_1_4),
            "9.1.4" => Ok(&LAYOUT_9_1_4),
            "9.1.6" => Ok(&LAYOUT_9_1_6),
            _ => fail(
                ErrorKind::LayoutUnsupported,
                "render",
                format!("unsupported speaker layout '{name}'"),
            ),
        }
    }
}

#[inline]
fn equal_power_pair(position: f64) -> (f64, f64) {
    let angle = (PI * 0.5) * position;
    (angle.cos(), angle.sin())
}

fn eval_row(points: &[(f64, usize)], u: f64, weight: f64, output: &mut [f64; MAX_SPEAKER_CHANNELS]) {
    if points.is_empty() || weight == 0.0 {
        return;
    }
    if points.len() == 1 || u <= points[0].0 {
        output[points[0].1] += weight;
        return;
    }
    let last = points.len() - 1;
    if u >= points[last].0 {
        output[points[last].1] += weight;
        return;
    }
    for i in 0..last {
        let (x0, ch0) = points[i];
        let (x1, ch1) = points[i + 1];
        if u <= x1 {
            let amount = (u - x0) / (x1 - x0);
            let (lower, upper) = equal_power_pair(amount);
            output[ch0] += weight * lower;
            output[ch1] += weight * upper;
            return;
        }
    }
}

fn eval_layer(
    rows: &[SpeakerRow],
    u: f64,
    v: f64,
    weight: f64,
    output: &mut [f64; MAX_SPEAKER_CHANNELS],
) {
    if rows.is_empty() || weight == 0.0 {
        return;
    }
    if rows.len() == 1 || v <= rows[0].y {
        eval_row(rows[0].points, u, weight, output);
        return;
    }
    let last = rows.len() - 1;
    if v >= rows[last].y {
        eval_row(rows[last].points, u, weight, output);
        return;
    }
    for i in 0..last {
        let y0 = rows[i].y;
        let y1 = rows[i + 1].y;
        if v <= y1 {
            let amount = (v - y0) / (y1 - y0);
            let (lower, upper) = equal_power_pair(amount);
            eval_row(rows[i].points, u, weight * lower, output);
            eval_row(rows[i + 1].points, u, weight * upper, output);
            return;
        }
    }
}

fn render_point(
    layout: &SpeakerLayout,
    position: &[u16; 3],
    object_gain: f64,
    output: &mut [f64; MAX_SPEAKER_CHANNELS],
) {
    output.fill(0.0);
    let u = f64::from(position[0]) / Q15_SCALE;
    let v = f64::from(position[1]) / Q15_SCALE;
    let w = f64::from(position[2]) / Q15_SCALE;
    if layout.height_rows.is_empty() {
        let gain = if layout.stereo_attenuation {
            let y_term = (v / 0.6).clamp(0.0, 1.0);
            let z_term = ((w - 0.2) / 0.8).clamp(0.0, 1.0);
            let amount = (y_term + z_term).clamp(0.0, 1.0);
            10f64.powf(ATTENUATION_DB * amount / 20.0) * object_gain
        } else {
            let z_term = ((w - 0.2) / 0.8).clamp(0.0, 1.0);
            10f64.powf(HEIGHT_FOLDDOWN_DB * z_term / 20.0) * object_gain
        };
        eval_layer(layout.floor_rows, u, v, gain, output);
    } else {
        let (floor_w, height_w) = equal_power_pair(w.clamp(0.0, 1.0));
        eval_layer(layout.floor_rows, u, v, floor_w * object_gain, output);
        eval_layer(layout.height_rows, u, v, height_w * object_gain, output);
    }
}

pub type Speaker20 = SpeakerRenderer;

pub struct SpeakerRenderer {
    layout: &'static SpeakerLayout,
    state: OamdState,
    current: [[f64; MAX_SPEAKER_CHANNELS]; OBJECTS],
    target: [[f64; MAX_SPEAKER_CHANNELS]; OBJECTS],
    step: [[f64; MAX_SPEAKER_CHANNELS]; OBJECTS],
    remaining: [[u32; MAX_SPEAKER_CHANNELS]; OBJECTS],
    channel_gains: [f64; MAX_SPEAKER_CHANNELS],
    scene: Option<([[f64; 3]; OBJECTS], [f64; OUTPUT_CHANNELS])>,
    metadata_offset: u32,
    had_payload: bool,
}

impl Default for SpeakerRenderer {
    fn default() -> Self {
        Self::new(SpeakerLayout::default_20())
    }
}

impl SpeakerRenderer {
    pub fn new(layout: &'static SpeakerLayout) -> Self {
        Self {
            layout,
            state: OamdState::new(),
            current: [[0.0; MAX_SPEAKER_CHANNELS]; OBJECTS],
            target: [[0.0; MAX_SPEAKER_CHANNELS]; OBJECTS],
            step: [[0.0; MAX_SPEAKER_CHANNELS]; OBJECTS],
            remaining: [[0; MAX_SPEAKER_CHANNELS]; OBJECTS],
            channel_gains: [1.0; MAX_SPEAKER_CHANNELS],
            scene: None,
            metadata_offset: 1473,
            had_payload: false,
        }
    }

    pub fn layout(&self) -> &'static SpeakerLayout {
        self.layout
    }

    pub fn channels(&self) -> usize {
        self.layout.channels
    }

    pub fn set_gains(&mut self, gains: &[f64; OUTPUT_CHANNELS]) {
        for (slot, &value) in self.channel_gains.iter_mut().zip(gains.iter()) {
            *slot = if value.is_finite() { value } else { 1.0 };
        }
    }

    pub fn take_scene(&mut self) -> Option<([[f64; 3]; OBJECTS], [f64; OUTPUT_CHANNELS])> {
        self.scene.take()
    }

    pub fn reset(&mut self) {
        self.state.reset();
        self.current = [[0.0; MAX_SPEAKER_CHANNELS]; OBJECTS];
        self.target = [[0.0; MAX_SPEAKER_CHANNELS]; OBJECTS];
        self.step = [[0.0; MAX_SPEAKER_CHANNELS]; OBJECTS];
        self.remaining = [[0; MAX_SPEAKER_CHANNELS]; OBJECTS];
        self.scene = None;
        self.had_payload = false;
    }

    pub fn process(&mut self, objects16: &[f32], update: Option<&OamdUpdate>, out: &mut [f64]) {
        let chs = self.layout.channels;
        debug_assert_eq!(objects16.len(), OUTPUT_CHANNELS * FRAME_SAMPLES);
        debug_assert_eq!(out.len(), FRAME_SAMPLES * chs);
        out.fill(0.0);
        self.had_payload = update.is_some();
        let mut ramp = 0u32;
        if let Some(update) = update {
            self.state.apply(update);
            ramp = update.ramp_duration_samples;
        }
        let positions = self.state.object_positions_q15();
        let event_count = usize::from(self.had_payload);
        let event_offset = self.metadata_offset;
        let event_ramp = ramp;
        let total_blocks = FRAME_SAMPLES / K_BLOCK;

        let mut event = 0usize;
        for block in 0..total_blocks {
            while event < event_count && aligned_block(event_offset) == block {
                self.apply_event(event_ramp, &positions);
                event += 1;
            }
            self.mix_block(objects16, out, block);
        }
        while event < event_count && aligned_block(event_offset) == total_blocks {
            self.apply_event(event_ramp, &positions);
            event += 1;
        }

        let mut scene_pos = [[0.0f64; 3]; OBJECTS];
        for object in 0..OBJECTS {
            let u = f64::from(positions[object][0]) / Q15_SCALE;
            let v = f64::from(positions[object][1]) / Q15_SCALE;
            let w = f64::from(positions[object][2]) / Q15_SCALE;
            scene_pos[object] = [u * 2.0 - 1.0, 1.0 - v * 2.0, w];
        }
        let mut levels = [0.0f64; OUTPUT_CHANNELS];
        for ch in 0..OUTPUT_CHANNELS {
            let base = ch * FRAME_SAMPLES;
            let mut sum = 0.0f64;
            for sample in 0..FRAME_SAMPLES {
                let s = f64::from(objects16[base + sample]);
                sum += s * s;
            }
            levels[ch] = (sum / FRAME_SAMPLES as f64).sqrt();
        }
        self.scene = Some((scene_pos, levels));
    }

    fn apply_event(&mut self, ramp_duration: u32, positions: &[[u16; 3]; OBJECTS]) {
        let blocks = ramp_blocks(ramp_duration);
        let chs = self.layout.channels;
        for object in 0..OBJECTS {
            let mut next = [0.0f64; MAX_SPEAKER_CHANNELS];
            render_point(self.layout, &positions[object], 1.0, &mut next);
            for channel in 0..chs {
                let difference = next[channel] - self.current[object][channel];
                self.target[object][channel] = next[channel];
                if difference.abs() >= GAIN_SNAP_THRESHOLD && blocks != 0 {
                    self.step[object][channel] = difference / f64::from(blocks);
                    self.remaining[object][channel] = blocks;
                } else {
                    self.current[object][channel] = next[channel];
                    self.step[object][channel] = 0.0;
                    self.remaining[object][channel] = 0;
                }
            }
        }
    }

    fn mix_block(&mut self, objects16: &[f32], out: &mut [f64], block: usize) {
        let start = block * K_BLOCK;
        let chs = self.layout.channels;
        if let Some(lfe_ch) = self.layout.lfe_channel {
            let lfe_gain = self.channel_gains[lfe_ch];
            if lfe_gain != 0.0 {
                for sample in 0..K_BLOCK {
                    out[(start + sample) * chs + lfe_ch] +=
                        f64::from(objects16[start + sample]) * lfe_gain;
                }
            }
        }
        for object in 0..OBJECTS {
            let source = (object + 1) * FRAME_SAMPLES;
            for channel in 0..chs {
                let active = self.remaining[object][channel] != 0;
                let fixed_gain = self.target[object][channel];
                if !active && fixed_gain == 0.0 {
                    continue;
                }
                let ch_gain = self.channel_gains[channel];
                if ch_gain != 0.0 {
                    for sample in 0..K_BLOCK {
                        let gain = if active {
                            self.current[object][channel]
                                + (sample as f64 / K_BLOCK as f64) * self.step[object][channel]
                        } else {
                            fixed_gain
                        };
                        out[(start + sample) * chs + channel] +=
                            f64::from(objects16[source + start + sample]) * gain * ch_gain;
                    }
                }
                if active {
                    self.current[object][channel] += self.step[object][channel];
                    self.remaining[object][channel] -= 1;
                    if self.remaining[object][channel] == 0 {
                        self.current[object][channel] = self.target[object][channel];
                    }
                } else {
                    self.current[object][channel] = self.target[object][channel];
                }
            }
        }
    }
}

fn aligned_block(sample: u32) -> usize {
    (sample as usize + K_BLOCK / 2 - 1) / K_BLOCK
}

fn ramp_blocks(duration: u32) -> u32 {
    ((duration as usize + K_BLOCK / 2 - 1) / K_BLOCK) as u32
}
