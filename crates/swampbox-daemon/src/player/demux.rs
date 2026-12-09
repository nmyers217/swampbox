use std::collections::VecDeque;
use std::io::{self, Read, Seek, SeekFrom};

use super::http_source::TrackErr;

#[derive(Debug, Clone, PartialEq, Eq)]
pub(crate) enum AudioCodec {
    Opus { pre_skip: u16 },
    Aac { audio_specific_config: Vec<u8> },
}

#[derive(Debug, Clone)]
pub(crate) struct StreamInfo {
    pub(crate) codec: AudioCodec,
    pub(crate) sample_rate: u32,
    pub(crate) duration_secs: f64,
}

#[derive(Debug)]
pub(crate) struct DemuxPacket {
    pub(crate) data: Vec<u8>,
}

pub(crate) trait ReadSeek: Read + Seek + Send {}
impl<T: Read + Seek + Send> ReadSeek for T {}

pub(crate) enum Demuxer {
    Webm(WebmDemuxer),
    Mp4(Mp4Demuxer),
}

impl Demuxer {
    pub(crate) fn open(mut src: Box<dyn ReadSeek>) -> Result<Self, TrackErr> {
        let mut magic = [0u8; 12];
        read_exact_io(&mut src, &mut magic, "probe header")?;
        src.seek(SeekFrom::Start(0))
            .map_err(|e| TrackErr::from_io("probe rewind", &e))?;

        if magic[0..4] == [0x1A, 0x45, 0xDF, 0xA3] {
            Ok(Self::Webm(WebmDemuxer::open(src)?))
        } else if &magic[4..8] == b"ftyp"
            || &magic[4..8] == b"moov"
            || &magic[4..8] == b"free"
            || &magic[4..8] == b"wide"
        {
            Ok(Self::Mp4(Mp4Demuxer::open(src)?))
        } else {
            Err(TrackErr::failed(format!(
                "unsupported container magic: {:02x?}",
                &magic[..8]
            )))
        }
    }

    pub(crate) fn info(&self) -> &StreamInfo {
        match self {
            Self::Webm(d) => &d.info,
            Self::Mp4(d) => &d.info,
        }
    }

    pub(crate) fn next_packet(&mut self) -> Result<Option<DemuxPacket>, TrackErr> {
        match self {
            Self::Webm(d) => d.next_packet(),
            Self::Mp4(d) => d.next_packet(),
        }
    }

    pub(crate) fn seek(&mut self, secs: f64) -> Result<f64, TrackErr> {
        match self {
            Self::Webm(d) => d.seek(secs),
            Self::Mp4(d) => d.seek(secs),
        }
    }
}

fn read_exact_io(r: &mut dyn Read, buf: &mut [u8], ctx: &str) -> Result<(), TrackErr> {
    r.read_exact(buf).map_err(|e| TrackErr::from_io(ctx, &e))
}

fn read_exact_opt(r: &mut dyn Read, buf: &mut [u8]) -> io::Result<bool> {
    let mut filled = 0;
    while filled < buf.len() {
        match r.read(&mut buf[filled..]) {
            Ok(0) => {
                if filled == 0 {
                    return Ok(false);
                }
                return Err(io::Error::new(
                    io::ErrorKind::UnexpectedEof,
                    "truncated read",
                ));
            }
            Ok(n) => filled += n,
            Err(e) => return Err(e),
        }
    }
    Ok(true)
}

fn map_eof_or_err<T>(ctx: &str, res: io::Result<T>) -> Result<Option<T>, TrackErr> {
    match res {
        Ok(v) => Ok(Some(v)),
        Err(e) if e.kind() == io::ErrorKind::UnexpectedEof => Ok(None),
        Err(e) if e.kind() == io::ErrorKind::ConnectionAborted => Ok(None),
        Err(e) => Err(TrackErr::from_io(ctx, &e)),
    }
}

// ===========================================================================
// WebM / Matroska (EBML) Demuxer
// ===========================================================================

const ID_EBML: u32 = 0x1A45_DFA3;
const ID_SEGMENT: u32 = 0x1853_8067;
const ID_SEEK_HEAD: u32 = 0x114D_9B74;
const ID_SEEK: u32 = 0x4DBB;
const ID_SEEK_ID: u32 = 0x53AB;
const ID_SEEK_POS: u32 = 0x53AC;
const ID_INFO: u32 = 0x1549_A966;
const ID_TIMECODE_SCALE: u32 = 0x002A_D7B1;
const ID_DURATION: u32 = 0x4489;
const ID_TRACKS: u32 = 0x1654_AE6B;
const ID_TRACK_ENTRY: u32 = 0xAE;
const ID_TRACK_NUMBER: u32 = 0xD7;
const ID_TRACK_TYPE: u32 = 0x83;
const ID_CODEC_ID: u32 = 0x86;
const ID_CODEC_PRIVATE: u32 = 0x63A2;
const ID_CODEC_DELAY: u32 = 0x56AA;
const ID_AUDIO: u32 = 0xE1;
const ID_SAMPLING_FREQ: u32 = 0xB5;
const ID_CUES: u32 = 0x1C53_BB6B;
const ID_CUE_POINT: u32 = 0xBB;
const ID_CUE_TIME: u32 = 0xB3;
const ID_CUE_TRACK_POS: u32 = 0xB7;
const ID_CUE_CLUSTER_POS: u32 = 0xF1;
const ID_CLUSTER: u32 = 0x1F43_B675;
const ID_CLUSTER_TIMECODE: u32 = 0xE7;
const ID_SIMPLE_BLOCK: u32 = 0xA3;
const ID_BLOCK_GROUP: u32 = 0xA0;
const ID_BLOCK: u32 = 0xA1;

#[derive(Debug, Clone, Copy)]
struct CueEntry {
    time_ticks: u64,
    cluster_pos: u64,
}

pub(crate) struct WebmDemuxer {
    src: Box<dyn ReadSeek>,
    info: StreamInfo,
    track_number: u64,
    timecode_scale_ns: u64,
    segment_data_start: u64,
    segment_end: Option<u64>,
    first_cluster_pos: u64,
    cues_offset: Option<u64>,
    cues_loaded: bool,
    cues: Vec<CueEntry>,
    in_cluster_end: Option<u64>,
    cluster_timecode: u64,
    last_block_ticks: u64,
    pending_frames: VecDeque<(Vec<u8>, u64)>,
}

impl WebmDemuxer {
    fn open(mut src: Box<dyn ReadSeek>) -> Result<Self, TrackErr> {
        let Some((id, size)) = read_ebml_header(&mut src)? else {
            return Err(TrackErr::failed("unexpected EOF reading EBML header"));
        };
        if id != ID_EBML {
            return Err(TrackErr::failed("missing EBML header"));
        }
        if let Some(sz) = size {
            skip_bytes(&mut src, sz)?;
        }

        let Some((seg_id, seg_size)) = read_ebml_header(&mut src)? else {
            return Err(TrackErr::failed("missing Matroska Segment"));
        };
        if seg_id != ID_SEGMENT {
            return Err(TrackErr::failed(format!(
                "expected Matroska Segment, got 0x{seg_id:x}"
            )));
        }
        let segment_data_start = stream_pos(&mut src)?;
        let segment_end = seg_size.map(|sz| segment_data_start.saturating_add(sz));

        let mut timecode_scale_ns: u64 = 1_000_000;
        let mut duration_ticks: Option<f64> = None;
        let mut track_number: Option<u64> = None;
        let mut codec: Option<AudioCodec> = None;
        let mut sample_rate: u32 = 48_000;
        let mut cues_offset: Option<u64> = None;
        let mut cues: Vec<CueEntry> = Vec::new();
        let mut cues_loaded = false;
        let mut first_cluster_pos: Option<u64> = None;

        while segment_end.is_none_or(|end| stream_pos(&mut src).unwrap_or(end) < end) {
            let elem_start = stream_pos(&mut src)?;
            let Some((eid, esize)) = read_ebml_header(&mut src)? else {
                break;
            };
            match eid {
                ID_SEEK_HEAD => {
                    if let Some(sz) = esize {
                        let buf = read_vec(&mut src, sz, 256 * 1024)?;
                        if let Some(pos) = parse_seek_head_for_cues(&buf) {
                            cues_offset = Some(segment_data_start.saturating_add(pos));
                        }
                    }
                }
                ID_INFO => {
                    if let Some(sz) = esize {
                        let buf = read_vec(&mut src, sz, 256 * 1024)?;
                        parse_info(&buf, &mut timecode_scale_ns, &mut duration_ticks);
                    }
                }
                ID_TRACKS => {
                    if let Some(sz) = esize {
                        let buf = read_vec(&mut src, sz, 512 * 1024)?;
                        parse_tracks(&buf, &mut track_number, &mut codec, &mut sample_rate);
                    }
                }
                ID_CUES => {
                    if let Some(sz) = esize {
                        let buf = read_vec(&mut src, sz, 4 * 1024 * 1024)?;
                        cues = parse_cues(&buf);
                        cues_loaded = true;
                    }
                }
                ID_CLUSTER => {
                    first_cluster_pos = Some(elem_start);
                    src.seek(SeekFrom::Start(elem_start))
                        .map_err(|e| TrackErr::from_io("seek first cluster", &e))?;
                    break;
                }
                _ => {
                    if let Some(sz) = esize {
                        skip_bytes(&mut src, sz)?;
                    } else {
                        break;
                    }
                }
            }
        }

        let Some(codec) = codec else {
            return Err(TrackErr::failed("no supported audio track in WebM"));
        };
        let Some(track_number) = track_number else {
            return Err(TrackErr::failed("missing WebM audio track number"));
        };
        let Some(first_cluster_pos) = first_cluster_pos else {
            return Err(TrackErr::failed("WebM stream has no clusters"));
        };

        let sample_rate = match codec {
            AudioCodec::Opus { .. } => 48_000,
            AudioCodec::Aac { .. } => sample_rate.max(1),
        };
        let duration_secs =
            duration_ticks.map_or(0.0, |d| d * (timecode_scale_ns as f64) / 1_000_000_000.0);

        Ok(Self {
            src,
            info: StreamInfo {
                codec,
                sample_rate,
                duration_secs,
            },
            track_number,
            timecode_scale_ns,
            segment_data_start,
            segment_end,
            first_cluster_pos,
            cues_offset,
            cues_loaded,
            cues,
            in_cluster_end: None,
            cluster_timecode: 0,
            last_block_ticks: 0,
            pending_frames: VecDeque::new(),
        })
    }

    fn next_packet(&mut self) -> Result<Option<DemuxPacket>, TrackErr> {
        loop {
            if let Some((frame, ts)) = self.pending_frames.pop_front() {
                self.last_block_ticks = ts;
                return Ok(Some(DemuxPacket { data: frame }));
            }

            let pos = stream_pos(&mut self.src)?;
            if self.segment_end.is_some_and(|end| pos >= end) {
                return Ok(None);
            }

            if let Some(cend) = self.in_cluster_end
                && pos >= cend
            {
                self.in_cluster_end = None;
            }

            let Some((eid, esize)) = read_ebml_header(&mut self.src)? else {
                return Ok(None);
            };

            match eid {
                ID_CLUSTER => {
                    let data_start = stream_pos(&mut self.src)?;
                    self.in_cluster_end = esize.map(|sz| data_start.saturating_add(sz));
                    self.cluster_timecode = 0;
                }
                ID_CLUSTER_TIMECODE => {
                    if let Some(sz) = esize {
                        let buf = read_vec(&mut self.src, sz, 16)?;
                        self.cluster_timecode = read_be_uint(&buf);
                    }
                }
                ID_SIMPLE_BLOCK => {
                    let Some(sz) = esize else {
                        return Err(TrackErr::failed("unknown-size SimpleBlock"));
                    };
                    let buf = read_vec(&mut self.src, sz, 4 * 1024 * 1024)?;
                    self.push_block_frames(&buf)?;
                }
                ID_BLOCK_GROUP => {
                    let Some(sz) = esize else {
                        return Err(TrackErr::failed("unknown-size BlockGroup"));
                    };
                    let buf = read_vec(&mut self.src, sz, 4 * 1024 * 1024)?;
                    let mut off = 0;
                    while let Some((cid, cdata, next)) = parse_ebml_slice(&buf, off) {
                        off = next;
                        if cid == ID_BLOCK {
                            self.push_block_frames(cdata)?;
                        }
                    }
                }
                _ => {
                    if let Some(sz) = esize {
                        skip_bytes(&mut self.src, sz)?;
                    } else {
                        return Ok(None);
                    }
                }
            }
        }
    }

    fn push_block_frames(&mut self, block: &[u8]) -> Result<(), TrackErr> {
        let Some((trk, used)) = parse_vint_size(block) else {
            return Ok(());
        };
        if trk != self.track_number || block.len() < used + 3 {
            return Ok(());
        }
        let rel_ts = i16::from_be_bytes([block[used], block[used + 1]]);
        let block_ts = self
            .cluster_timecode
            .saturating_add_signed(i64::from(rel_ts));
        let flags = block[used + 2];
        let lacing = (flags >> 1) & 0x03;
        let payload = &block[used + 3..];
        if payload.is_empty() {
            return Ok(());
        }

        match lacing {
            0 => {
                self.pending_frames.push_back((payload.to_vec(), block_ts));
            }
            1 => {
                // Xiph lacing
                let count = usize::from(payload[0]) + 1;
                let mut pos = 1usize;
                let mut sizes = Vec::with_capacity(count);
                for _ in 0..count - 1 {
                    let mut sz = 0usize;
                    while pos < payload.len() {
                        let b = payload[pos];
                        pos += 1;
                        sz += usize::from(b);
                        if b != 255 {
                            break;
                        }
                    }
                    sizes.push(sz);
                }
                let mut data_pos = pos;
                for sz in sizes {
                    if data_pos + sz > payload.len() {
                        return Err(TrackErr::failed("truncated Xiph laced block"));
                    }
                    self.pending_frames
                        .push_back((payload[data_pos..data_pos + sz].to_vec(), block_ts));
                    data_pos += sz;
                }
                if data_pos < payload.len() {
                    self.pending_frames
                        .push_back((payload[data_pos..].to_vec(), block_ts));
                }
            }
            2 => {
                // Fixed-size lacing
                let count = usize::from(payload[0]) + 1;
                let data = &payload[1..];
                if data.len().is_multiple_of(count) {
                    let sz = data.len() / count;
                    for chunk in data.chunks_exact(sz) {
                        self.pending_frames.push_back((chunk.to_vec(), block_ts));
                    }
                }
            }
            3 => {
                // EBML lacing
                let count = usize::from(payload[0]) + 1;
                let mut pos = 1usize;
                let mut sizes = Vec::with_capacity(count);
                let Some((first_sz, n)) = parse_vint_size(&payload[pos..]) else {
                    return Err(TrackErr::failed("bad EBML lace size"));
                };
                pos += n;
                let mut prev = first_sz.cast_signed();
                sizes.push(first_sz as usize);
                for _ in 1..count - 1 {
                    let Some((delta, dn)) = parse_vint_signed(&payload[pos..]) else {
                        return Err(TrackErr::failed("bad EBML lace delta"));
                    };
                    pos += dn;
                    prev += delta;
                    if prev < 0 {
                        return Err(TrackErr::failed("negative EBML lace size"));
                    }
                    sizes.push(prev as usize);
                }
                let mut data_pos = pos;
                for sz in sizes {
                    if data_pos + sz > payload.len() {
                        return Err(TrackErr::failed("truncated EBML laced block"));
                    }
                    self.pending_frames
                        .push_back((payload[data_pos..data_pos + sz].to_vec(), block_ts));
                    data_pos += sz;
                }
                if data_pos < payload.len() {
                    self.pending_frames
                        .push_back((payload[data_pos..].to_vec(), block_ts));
                }
            }
            _ => {}
        }
        Ok(())
    }

    fn ensure_cues_loaded(&mut self) {
        if self.cues_loaded {
            return;
        }
        self.cues_loaded = true;
        let Some(off) = self.cues_offset else {
            return;
        };
        if self.src.seek(SeekFrom::Start(off)).is_err() {
            return;
        }
        if let Ok(Some((ID_CUES, Some(sz)))) = read_ebml_header(&mut self.src)
            && let Ok(buf) = read_vec(&mut self.src, sz, 4 * 1024 * 1024)
        {
            self.cues = parse_cues(&buf);
        }
    }

    fn seek(&mut self, secs: f64) -> Result<f64, TrackErr> {
        self.pending_frames.clear();
        self.in_cluster_end = None;

        if secs <= 0.0 {
            self.src
                .seek(SeekFrom::Start(self.first_cluster_pos))
                .map_err(|e| TrackErr::from_io("seek start", &e))?;
            self.cluster_timecode = 0;
            return Ok(0.0);
        }

        self.ensure_cues_loaded();
        let target_ticks = ((secs * 1_000_000_000.0) / self.timecode_scale_ns as f64) as u64;

        let mut landed_ticks = if self.cues.is_empty() {
            // Fallback when Cues are absent: linear scan of clusters.
            self.src
                .seek(SeekFrom::Start(self.first_cluster_pos))
                .map_err(|e| TrackErr::from_io("seek scan start", &e))?;
            let mut best_pos = self.first_cluster_pos;
            let mut best_ticks = 0u64;

            while self
                .segment_end
                .is_none_or(|end| stream_pos(&mut self.src).unwrap_or(end) < end)
            {
                let elem_start = stream_pos(&mut self.src)?;
                let Some((eid, esize)) = read_ebml_header(&mut self.src)? else {
                    break;
                };
                if eid == ID_CLUSTER {
                    let cluster_data_start = stream_pos(&mut self.src)?;
                    let mut tc = 0u64;
                    if let Some((ID_CLUSTER_TIMECODE, Some(tsz))) = read_ebml_header(&mut self.src)?
                    {
                        let tb = read_vec(&mut self.src, tsz, 16)?;
                        tc = read_be_uint(&tb);
                    }
                    if tc > target_ticks {
                        break;
                    }
                    best_pos = elem_start;
                    best_ticks = tc;
                    if let Some(sz) = esize {
                        self.src
                            .seek(SeekFrom::Start(cluster_data_start.saturating_add(sz)))
                            .map_err(|e| TrackErr::from_io("skip cluster", &e))?;
                    } else {
                        break;
                    }
                } else if let Some(sz) = esize {
                    skip_bytes(&mut self.src, sz)?;
                } else {
                    break;
                }
            }

            self.src
                .seek(SeekFrom::Start(best_pos))
                .map_err(|e| TrackErr::from_io("seek scanned cluster", &e))?;
            self.cluster_timecode = best_ticks;
            best_ticks
        } else {
            let idx = self
                .cues
                .partition_point(|c| c.time_ticks <= target_ticks)
                .saturating_sub(1);
            let cue = self.cues[idx];
            let abs_pos = self.segment_data_start.saturating_add(cue.cluster_pos);
            self.src
                .seek(SeekFrom::Start(abs_pos))
                .map_err(|e| TrackErr::from_io("seek cue cluster", &e))?;
            self.cluster_timecode = cue.time_ticks;
            cue.time_ticks
        };

        // Advance within the cluster to the first packet at or after `target_ticks` for
        // packet-accurate seeking (~20ms for Opus).
        while let Some(pkt) = self.next_packet()? {
            if self.last_block_ticks >= target_ticks {
                landed_ticks = self.last_block_ticks;
                self.pending_frames
                    .push_front((pkt.data, self.last_block_ticks));
                break;
            }
            landed_ticks = self.last_block_ticks;
        }

        Ok((landed_ticks as f64) * (self.timecode_scale_ns as f64) / 1_000_000_000.0)
    }
}

fn stream_pos(r: &mut dyn Seek) -> Result<u64, TrackErr> {
    r.stream_position()
        .map_err(|e| TrackErr::from_io("stream_position", &e))
}

fn skip_bytes(r: &mut dyn Seek, n: u64) -> Result<(), TrackErr> {
    let cur = stream_pos(r)?;
    r.seek(SeekFrom::Start(cur.saturating_add(n)))
        .map_err(|e| TrackErr::from_io("skip bytes", &e))?;
    Ok(())
}

fn read_vec(r: &mut dyn Read, sz: u64, limit: usize) -> Result<Vec<u8>, TrackErr> {
    let len = usize::try_from(sz).map_err(|_| TrackErr::failed("EBML element too large"))?;
    if len > limit {
        return Err(TrackErr::failed(format!(
            "EBML element exceeds limit ({len} > {limit})"
        )));
    }
    let mut buf = vec![0u8; len];
    read_exact_io(r, &mut buf, "read EBML element")?;
    Ok(buf)
}

fn read_ebml_header(r: &mut dyn Read) -> Result<Option<(u32, Option<u64>)>, TrackErr> {
    let mut first = [0u8; 1];
    if !map_eof_or_err("read EBML id", read_exact_opt(r, &mut first))?.unwrap_or(false) {
        return Ok(None);
    }
    let id_len = first[0].leading_zeros() as usize + 1;
    if id_len > 4 {
        return Err(TrackErr::failed("invalid EBML ID VINT"));
    }
    let mut id = u32::from(first[0]);
    if id_len > 1 {
        let mut rest = [0u8; 3];
        read_exact_io(r, &mut rest[..id_len - 1], "read EBML id tail")?;
        for &b in &rest[..id_len - 1] {
            id = (id << 8) | u32::from(b);
        }
    }

    let mut sz_first = [0u8; 1];
    read_exact_io(r, &mut sz_first, "read EBML size")?;
    let sz_len = sz_first[0].leading_zeros() as usize + 1;
    if sz_len > 8 {
        return Err(TrackErr::failed("invalid EBML size VINT"));
    }
    let mask = if sz_len == 8 {
        0u8
    } else {
        (1u8 << (8 - sz_len)) - 1
    };
    let mut sz = u64::from(sz_first[0] & mask);
    let mut all_ones = u64::from(mask);
    if sz_len > 1 {
        let mut rest = [0u8; 7];
        read_exact_io(r, &mut rest[..sz_len - 1], "read EBML size tail")?;
        for &b in &rest[..sz_len - 1] {
            sz = (sz << 8) | u64::from(b);
            all_ones = (all_ones << 8) | 0xFF;
        }
    }
    let size = if sz == all_ones { None } else { Some(sz) };
    Ok(Some((id, size)))
}

fn parse_vint_size(buf: &[u8]) -> Option<(u64, usize)> {
    let first = *buf.first()?;
    let len = first.leading_zeros() as usize + 1;
    if len > 8 || buf.len() < len {
        return None;
    }
    let mask = if len == 8 {
        0u8
    } else {
        (1u8 << (8 - len)) - 1
    };
    let mut val = u64::from(first & mask);
    for &b in &buf[1..len] {
        val = (val << 8) | u64::from(b);
    }
    Some((val, len))
}

fn parse_vint_signed(buf: &[u8]) -> Option<(i64, usize)> {
    let (raw, len) = parse_vint_size(buf)?;
    let bias: i64 = (1i64 << (7 * len - 1)) - 1;
    Some((raw.cast_signed() - bias, len))
}

fn parse_ebml_slice(buf: &[u8], off: usize) -> Option<(u32, &[u8], usize)> {
    if off >= buf.len() {
        return None;
    }
    let first = buf[off];
    let id_len = first.leading_zeros() as usize + 1;
    if id_len > 4 || off + id_len > buf.len() {
        return None;
    }
    let mut id = 0u32;
    for &b in &buf[off..off + id_len] {
        id = (id << 8) | u32::from(b);
    }
    let (sz, sz_len) = parse_vint_size(&buf[off + id_len..])?;
    let start = off + id_len + sz_len;
    let end = start.checked_add(usize::try_from(sz).ok()?)?;
    if end > buf.len() {
        return None;
    }
    Some((id, &buf[start..end], end))
}

fn read_be_uint(buf: &[u8]) -> u64 {
    let mut val = 0u64;
    for &b in buf.iter().take(8) {
        val = (val << 8) | u64::from(b);
    }
    val
}

fn read_be_float(buf: &[u8]) -> Option<f64> {
    match buf.len() {
        4 => Some(f64::from(f32::from_be_bytes(buf.try_into().ok()?))),
        8 => Some(f64::from_be_bytes(buf.try_into().ok()?)),
        _ => None,
    }
}

fn parse_seek_head_for_cues(buf: &[u8]) -> Option<u64> {
    let mut off = 0;
    while let Some((eid, edata, next)) = parse_ebml_slice(buf, off) {
        off = next;
        if eid != ID_SEEK {
            continue;
        }
        let mut s_off = 0;
        let mut seek_id: Option<u32> = None;
        let mut seek_pos: Option<u64> = None;
        while let Some((sid, sdata, snext)) = parse_ebml_slice(edata, s_off) {
            s_off = snext;
            match sid {
                ID_SEEK_ID => seek_id = Some(read_be_uint(sdata) as u32),
                ID_SEEK_POS => seek_pos = Some(read_be_uint(sdata)),
                _ => {}
            }
        }
        if seek_id == Some(ID_CUES) {
            return seek_pos;
        }
    }
    None
}

fn parse_info(buf: &[u8], timecode_scale_ns: &mut u64, duration_ticks: &mut Option<f64>) {
    let mut off = 0;
    while let Some((eid, edata, next)) = parse_ebml_slice(buf, off) {
        off = next;
        match eid {
            ID_TIMECODE_SCALE => {
                let v = read_be_uint(edata);
                if v > 0 {
                    *timecode_scale_ns = v;
                }
            }
            ID_DURATION => {
                *duration_ticks = read_be_float(edata);
            }
            _ => {}
        }
    }
}

fn parse_tracks(
    buf: &[u8],
    out_track_num: &mut Option<u64>,
    out_codec: &mut Option<AudioCodec>,
    out_rate: &mut u32,
) {
    let mut off = 0;
    while let Some((eid, edata, next)) = parse_ebml_slice(buf, off) {
        off = next;
        if eid != ID_TRACK_ENTRY {
            continue;
        }
        let mut t_off = 0;
        let mut tnum: Option<u64> = None;
        let mut ttype: u64 = 0;
        let mut codec_id = String::new();
        let mut codec_private: Vec<u8> = Vec::new();
        let mut codec_delay_ns: u64 = 0;
        let mut sr: u32 = 48_000;

        while let Some((fid, fdata, fnext)) = parse_ebml_slice(edata, t_off) {
            t_off = fnext;
            match fid {
                ID_TRACK_NUMBER => tnum = Some(read_be_uint(fdata)),
                ID_TRACK_TYPE => ttype = read_be_uint(fdata),
                ID_CODEC_ID => codec_id = String::from_utf8_lossy(fdata).into_owned(),
                ID_CODEC_PRIVATE => codec_private = fdata.to_vec(),
                ID_CODEC_DELAY => codec_delay_ns = read_be_uint(fdata),
                ID_AUDIO => {
                    let mut a_off = 0;
                    while let Some((aid, adata, anext)) = parse_ebml_slice(fdata, a_off) {
                        a_off = anext;
                        if aid == ID_SAMPLING_FREQ
                            && let Some(f) = read_be_float(adata)
                            && f > 0.0
                        {
                            sr = f.round() as u32;
                        }
                    }
                }
                _ => {}
            }
        }

        if ttype != 2 && !codec_id.starts_with("A_") {
            continue;
        }
        let parsed_codec = match codec_id.as_str() {
            "A_OPUS" => {
                let pre_skip = if codec_private.len() >= 12 && &codec_private[..8] == b"OpusHead" {
                    u16::from_le_bytes([codec_private[10], codec_private[11]])
                } else {
                    ((codec_delay_ns * 48) / 1_000_000) as u16
                };
                Some(AudioCodec::Opus { pre_skip })
            }
            "A_AAC" => Some(AudioCodec::Aac {
                audio_specific_config: codec_private,
            }),
            _ => None,
        };
        if let (Some(num), Some(c)) = (tnum, parsed_codec) {
            *out_track_num = Some(num);
            *out_codec = Some(c);
            *out_rate = sr;
            return;
        }
    }
}

fn parse_cues(buf: &[u8]) -> Vec<CueEntry> {
    let mut out = Vec::new();
    let mut off = 0;
    while let Some((eid, edata, next)) = parse_ebml_slice(buf, off) {
        off = next;
        if eid != ID_CUE_POINT {
            continue;
        }
        let mut c_off = 0;
        let mut time_ticks: Option<u64> = None;
        let mut cluster_pos: Option<u64> = None;
        while let Some((cid, cdata, cnext)) = parse_ebml_slice(edata, c_off) {
            c_off = cnext;
            match cid {
                ID_CUE_TIME => time_ticks = Some(read_be_uint(cdata)),
                ID_CUE_TRACK_POS => {
                    let mut p_off = 0;
                    while let Some((pid, pdata, pnext)) = parse_ebml_slice(cdata, p_off) {
                        p_off = pnext;
                        if pid == ID_CUE_CLUSTER_POS {
                            cluster_pos = Some(read_be_uint(pdata));
                        }
                    }
                }
                _ => {}
            }
        }
        if let (Some(t), Some(pos)) = (time_ticks, cluster_pos) {
            out.push(CueEntry {
                time_ticks: t,
                cluster_pos: pos,
            });
        }
    }
    out.sort_by_key(|c| c.time_ticks);
    out
}

// ===========================================================================
// MP4 / ISOBMFF Demuxer (Fragmented DASH moof/mdat + Standard stbl/mdat)
// ===========================================================================

#[derive(Debug, Clone, Copy)]
struct Mp4Sample {
    offset: u64,
    size: u32,
    dts: u64,
}

#[derive(Debug, Clone, Copy)]
struct SidxSegment {
    offset: u64,
    start_secs: f64,
    duration_secs: f64,
}

#[derive(Debug, Clone)]
struct Mp4TrackMeta {
    track_id: u32,
    timescale: u32,
    duration_ticks: u64,
    codec: AudioCodec,
    sample_rate: u32,
    default_sample_duration: u32,
    default_sample_size: u32,
    static_samples: Vec<Mp4Sample>,
}

pub(crate) struct Mp4Demuxer {
    src: Box<dyn ReadSeek>,
    info: StreamInfo,
    track: Mp4TrackMeta,
    fragmented: bool,
    sidx: Vec<SidxSegment>,
    first_moof_offset: Option<u64>,
    next_box_offset: u64,
    current_samples: Vec<Mp4Sample>,
    sample_idx: usize,
}

impl Mp4Demuxer {
    fn open(mut src: Box<dyn ReadSeek>) -> Result<Self, TrackErr> {
        let mut pos = 0u64;
        let mut track: Option<Mp4TrackMeta> = None;
        let mut mvhd_duration_secs = 0.0f64;
        let mut sidx: Vec<SidxSegment> = Vec::new();
        let mut first_moof_offset: Option<u64> = None;

        loop {
            src.seek(SeekFrom::Start(pos))
                .map_err(|e| TrackErr::from_io("mp4 seek box", &e))?;
            let Some((btype, data_start, box_end)) = read_box_header(&mut src, pos)? else {
                break;
            };
            let data_len = box_end.saturating_sub(data_start);

            match &btype {
                b"moov" => {
                    let buf = read_vec(&mut src, data_len, 8 * 1024 * 1024)?;
                    let (parsed_track, mvhd_dur) = parse_moov(&buf)?;
                    track = Some(parsed_track);
                    mvhd_duration_secs = mvhd_dur;
                }
                b"sidx" => {
                    let buf = read_vec(&mut src, data_len, 2 * 1024 * 1024)?;
                    sidx.extend(parse_sidx(&buf, box_end));
                }
                b"moof" => {
                    first_moof_offset = Some(pos);
                    break;
                }
                b"mdat" if track.as_ref().is_some_and(|t| !t.static_samples.is_empty()) => {
                    break;
                }
                _ => {}
            }

            if box_end <= pos {
                break;
            }
            pos = box_end;
        }

        let Some(mut track) = track else {
            return Err(TrackErr::failed("no supported audio track in MP4"));
        };

        let fragmented = first_moof_offset.is_some() || track.static_samples.is_empty();
        let sidx_duration: f64 = sidx.iter().map(|s| s.duration_secs).sum();
        let duration_secs = if track.duration_ticks > 0 && track.timescale > 0 {
            track.duration_ticks as f64 / f64::from(track.timescale)
        } else if sidx_duration > 0.0 {
            sidx_duration
        } else {
            mvhd_duration_secs
        };

        let sample_rate = match track.codec {
            AudioCodec::Opus { .. } => 48_000,
            AudioCodec::Aac { .. } => track.sample_rate.max(1),
        };

        let initial_samples = if fragmented {
            Vec::new()
        } else {
            std::mem::take(&mut track.static_samples)
        };
        let next_box_offset = first_moof_offset.unwrap_or(pos);

        Ok(Self {
            src,
            info: StreamInfo {
                codec: track.codec.clone(),
                sample_rate,
                duration_secs,
            },
            track,
            fragmented,
            sidx,
            first_moof_offset,
            next_box_offset,
            current_samples: initial_samples,
            sample_idx: 0,
        })
    }

    fn next_packet(&mut self) -> Result<Option<DemuxPacket>, TrackErr> {
        loop {
            if self.sample_idx < self.current_samples.len() {
                let sample = self.current_samples[self.sample_idx];
                self.sample_idx += 1;
                if sample.size == 0 {
                    continue;
                }
                let cur = stream_pos(&mut self.src)?;
                if cur != sample.offset {
                    self.src
                        .seek(SeekFrom::Start(sample.offset))
                        .map_err(|e| TrackErr::from_io("mp4 seek sample", &e))?;
                }
                let mut data = vec![0u8; sample.size as usize];
                read_exact_io(&mut self.src, &mut data, "mp4 read sample")?;
                return Ok(Some(DemuxPacket { data }));
            }

            if !self.fragmented {
                return Ok(None);
            }

            if !self.load_next_fragment()? {
                return Ok(None);
            }
        }
    }

    fn load_next_fragment(&mut self) -> Result<bool, TrackErr> {
        loop {
            self.src
                .seek(SeekFrom::Start(self.next_box_offset))
                .map_err(|e| TrackErr::from_io("mp4 seek fragment", &e))?;
            let Some((btype, data_start, box_end)) =
                read_box_header(&mut self.src, self.next_box_offset)?
            else {
                return Ok(false);
            };
            let box_start = self.next_box_offset;
            self.next_box_offset = box_end;

            if &btype == b"moof" {
                let data_len = box_end.saturating_sub(data_start);
                let buf = read_vec(&mut self.src, data_len, 2 * 1024 * 1024)?;
                let samples = parse_moof(&buf, box_start, &self.track);
                if !samples.is_empty() {
                    self.current_samples = samples;
                    self.sample_idx = 0;
                    return Ok(true);
                }
            }
            if box_end <= box_start {
                return Ok(false);
            }
        }
    }

    fn seek(&mut self, secs: f64) -> Result<f64, TrackErr> {
        let clamped = secs.max(0.0);
        if !self.fragmented {
            let target_dts = (clamped * f64::from(self.track.timescale)) as u64;
            let idx = self
                .current_samples
                .partition_point(|s| s.dts <= target_dts)
                .saturating_sub(1);
            self.sample_idx = idx;
            let actual = self
                .current_samples
                .get(idx)
                .map_or(0.0, |s| s.dts as f64 / f64::from(self.track.timescale));
            return Ok(actual);
        }

        self.current_samples.clear();
        self.sample_idx = 0;

        if !self.sidx.is_empty() {
            let idx = self
                .sidx
                .partition_point(|s| s.start_secs <= clamped)
                .saturating_sub(1);
            let seg = self.sidx[idx];
            self.next_box_offset = seg.offset;
            if self.load_next_fragment()? {
                let target_dts = (clamped * f64::from(self.track.timescale)) as u64;
                let sidx = self
                    .current_samples
                    .partition_point(|s| s.dts <= target_dts)
                    .saturating_sub(1);
                self.sample_idx = sidx;
                let actual = self.current_samples.get(sidx).map_or(seg.start_secs, |s| {
                    s.dts as f64 / f64::from(self.track.timescale)
                });
                return Ok(actual);
            }
            return Ok(seg.start_secs);
        }

        // Fragmented MP4 without sidx: start from first moof and skip fragments until target_dts.
        let Some(first_moof) = self.first_moof_offset else {
            return Ok(0.0);
        };
        self.next_box_offset = first_moof;
        let target_dts = (clamped * f64::from(self.track.timescale)) as u64;
        while self.load_next_fragment()? {
            if self
                .current_samples
                .last()
                .is_some_and(|last| last.dts >= target_dts)
            {
                let sidx = self
                    .current_samples
                    .partition_point(|s| s.dts <= target_dts)
                    .saturating_sub(1);
                self.sample_idx = sidx;
                let actual = self
                    .current_samples
                    .get(sidx)
                    .map_or(0.0, |s| s.dts as f64 / f64::from(self.track.timescale));
                return Ok(actual);
            }
        }
        Ok(0.0)
    }
}

fn read_box_header(
    r: &mut dyn Read,
    box_start: u64,
) -> Result<Option<([u8; 4], u64, u64)>, TrackErr> {
    let mut hdr = [0u8; 8];
    if !map_eof_or_err("read mp4 box header", read_exact_opt(r, &mut hdr))?.unwrap_or(false) {
        return Ok(None);
    }
    let size32 = u32::from_be_bytes([hdr[0], hdr[1], hdr[2], hdr[3]]);
    let btype = [hdr[4], hdr[5], hdr[6], hdr[7]];
    let (size, header_len) = if size32 == 1 {
        let mut ext = [0u8; 8];
        read_exact_io(r, &mut ext, "read mp4 extended box size")?;
        (u64::from_be_bytes(ext), 16u64)
    } else if size32 == 0 {
        return Ok(None);
    } else {
        (u64::from(size32), 8u64)
    };
    if size < header_len {
        return Err(TrackErr::failed("invalid MP4 box size"));
    }
    Ok(Some((
        btype,
        box_start.saturating_add(header_len),
        box_start.saturating_add(size),
    )))
}

fn iter_boxes(buf: &[u8]) -> impl Iterator<Item = ([u8; 4], &[u8])> {
    let mut pos = 0usize;
    std::iter::from_fn(move || {
        if pos + 8 > buf.len() {
            return None;
        }
        let size32 = u32::from_be_bytes(buf[pos..pos + 4].try_into().ok()?);
        let btype: [u8; 4] = buf[pos + 4..pos + 8].try_into().ok()?;
        let (size, hdr_len) = if size32 == 1 {
            if pos + 16 > buf.len() {
                return None;
            }
            let sz = u64::from_be_bytes(buf[pos + 8..pos + 16].try_into().ok()?);
            (usize::try_from(sz).ok()?, 16)
        } else if size32 == 0 {
            (buf.len() - pos, 8)
        } else {
            (size32 as usize, 8)
        };
        if size < hdr_len || pos + size > buf.len() {
            return None;
        }
        let body = &buf[pos + hdr_len..pos + size];
        pos += size;
        Some((btype, body))
    })
}

fn parse_moov(buf: &[u8]) -> Result<(Mp4TrackMeta, f64), TrackErr> {
    let mut mvhd_dur_secs = 0.0f64;
    let mut trex_defaults: Vec<(u32, u32, u32)> = Vec::new();
    let mut chosen: Option<Mp4TrackMeta> = None;

    for (btype, body) in iter_boxes(buf) {
        match &btype {
            b"mvhd" if body.len() >= 20 => {
                let ver = body[0];
                if ver == 1 && body.len() >= 32 {
                    let ts = u32::from_be_bytes(body[20..24].try_into().unwrap());
                    let dur = u64::from_be_bytes(body[24..32].try_into().unwrap());
                    if ts > 0 {
                        mvhd_dur_secs = dur as f64 / f64::from(ts);
                    }
                } else if ver == 0 {
                    let ts = u32::from_be_bytes(body[12..16].try_into().unwrap());
                    let dur = u32::from_be_bytes(body[16..20].try_into().unwrap());
                    if ts > 0 {
                        mvhd_dur_secs = f64::from(dur) / f64::from(ts);
                    }
                }
            }
            b"mvex" => {
                for (ct, cb) in iter_boxes(body) {
                    if &ct == b"trex" && cb.len() >= 20 {
                        let tid = u32::from_be_bytes(cb[4..8].try_into().unwrap());
                        let def_dur = u32::from_be_bytes(cb[12..16].try_into().unwrap());
                        let def_sz = u32::from_be_bytes(cb[16..20].try_into().unwrap());
                        trex_defaults.push((tid, def_dur, def_sz));
                    }
                }
            }
            b"trak" if chosen.is_none() => {
                if let Some(meta) = parse_trak(body) {
                    chosen = Some(meta);
                }
            }
            _ => {}
        }
    }

    let mut meta =
        chosen.ok_or_else(|| TrackErr::failed("no supported audio track found in moov"))?;
    if let Some(&(_, def_dur, def_sz)) = trex_defaults.iter().find(|t| t.0 == meta.track_id) {
        meta.default_sample_duration = def_dur;
        meta.default_sample_size = def_sz;
    }
    Ok((meta, mvhd_dur_secs))
}

fn parse_trak(buf: &[u8]) -> Option<Mp4TrackMeta> {
    let mut track_id = 1u32;
    let mut timescale = 44_100u32;
    let mut duration_ticks = 0u64;
    let mut codec: Option<AudioCodec> = None;
    let mut sample_rate = 44_100u32;
    let mut static_samples = Vec::new();

    for (btype, body) in iter_boxes(buf) {
        match &btype {
            b"tkhd" if body.len() >= 24 => {
                let ver = body[0];
                track_id = if ver == 1 && body.len() >= 24 {
                    u32::from_be_bytes(body[20..24].try_into().ok()?)
                } else {
                    u32::from_be_bytes(body[12..16].try_into().ok()?)
                };
            }
            b"mdia" => {
                for (mt, mb) in iter_boxes(body) {
                    match &mt {
                        b"mdhd" if mb.len() >= 20 => {
                            let ver = mb[0];
                            if ver == 1 && mb.len() >= 32 {
                                timescale = u32::from_be_bytes(mb[20..24].try_into().ok()?);
                                duration_ticks = u64::from_be_bytes(mb[24..32].try_into().ok()?);
                            } else if ver == 0 {
                                timescale = u32::from_be_bytes(mb[12..16].try_into().ok()?);
                                duration_ticks =
                                    u64::from(u32::from_be_bytes(mb[16..20].try_into().ok()?));
                            }
                        }
                        b"minf" => {
                            for (it, ib) in iter_boxes(mb) {
                                if &it == b"stbl" {
                                    parse_stbl(
                                        ib,
                                        &mut codec,
                                        &mut sample_rate,
                                        &mut static_samples,
                                    );
                                }
                            }
                        }
                        _ => {}
                    }
                }
            }
            _ => {}
        }
    }

    Some(Mp4TrackMeta {
        track_id,
        timescale: timescale.max(1),
        duration_ticks,
        codec: codec?,
        sample_rate,
        default_sample_duration: 0,
        default_sample_size: 0,
        static_samples,
    })
}

fn parse_stbl(
    buf: &[u8],
    out_codec: &mut Option<AudioCodec>,
    out_rate: &mut u32,
    out_samples: &mut Vec<Mp4Sample>,
) {
    let mut stts: Vec<(u32, u32)> = Vec::new();
    let mut stsc: Vec<(u32, u32)> = Vec::new();
    let mut stsz_default = 0u32;
    let mut stsz_count = 0usize;
    let mut stsz_sizes: Vec<u32> = Vec::new();
    let mut chunk_offsets: Vec<u64> = Vec::new();

    for (btype, body) in iter_boxes(buf) {
        match &btype {
            b"stsd" if body.len() >= 8 => {
                for (et, eb) in iter_boxes(&body[8..]) {
                    if (&et == b"mp4a" || &et == b"Opus") && eb.len() >= 28 {
                        let sr = u32::from(u16::from_be_bytes([eb[24], eb[25]]));
                        if sr > 0 {
                            *out_rate = sr;
                        }
                        if &et == b"Opus" {
                            let mut pre_skip = 312u16;
                            for (st, sb) in iter_boxes(&eb[28..]) {
                                if &st == b"dOps" && sb.len() >= 4 {
                                    pre_skip = u16::from_be_bytes([sb[2], sb[3]]);
                                }
                            }
                            *out_codec = Some(AudioCodec::Opus { pre_skip });
                        } else {
                            let mut asc = Vec::new();
                            for (st, sb) in iter_boxes(&eb[28..]) {
                                if &st == b"esds" && sb.len() > 4 {
                                    asc = parse_esds_asc(&sb[4..]);
                                }
                            }
                            *out_codec = Some(AudioCodec::Aac {
                                audio_specific_config: asc,
                            });
                        }
                    }
                }
            }
            b"stts" if body.len() >= 8 => {
                let count = u32::from_be_bytes(body[4..8].try_into().unwrap()) as usize;
                let mut p = 8;
                for _ in 0..count {
                    if p + 8 > body.len() {
                        break;
                    }
                    let sc = u32::from_be_bytes(body[p..p + 4].try_into().unwrap());
                    let sd = u32::from_be_bytes(body[p + 4..p + 8].try_into().unwrap());
                    stts.push((sc, sd));
                    p += 8;
                }
            }
            b"stsc" if body.len() >= 8 => {
                let count = u32::from_be_bytes(body[4..8].try_into().unwrap()) as usize;
                let mut p = 8;
                for _ in 0..count {
                    if p + 12 > body.len() {
                        break;
                    }
                    let first_chunk = u32::from_be_bytes(body[p..p + 4].try_into().unwrap());
                    let spc = u32::from_be_bytes(body[p + 4..p + 8].try_into().unwrap());
                    stsc.push((first_chunk, spc));
                    p += 12;
                }
            }
            b"stsz" if body.len() >= 12 => {
                stsz_default = u32::from_be_bytes(body[4..8].try_into().unwrap());
                stsz_count = u32::from_be_bytes(body[8..12].try_into().unwrap()) as usize;
                if stsz_default == 0 {
                    stsz_sizes.reserve(stsz_count.min(262_144));
                    let mut p = 12;
                    for _ in 0..stsz_count {
                        if p + 4 > body.len() {
                            break;
                        }
                        stsz_sizes.push(u32::from_be_bytes(body[p..p + 4].try_into().unwrap()));
                        p += 4;
                    }
                }
            }
            b"stco" if body.len() >= 8 => {
                let count = u32::from_be_bytes(body[4..8].try_into().unwrap()) as usize;
                let mut p = 8;
                for _ in 0..count {
                    if p + 4 > body.len() {
                        break;
                    }
                    chunk_offsets.push(u64::from(u32::from_be_bytes(
                        body[p..p + 4].try_into().unwrap(),
                    )));
                    p += 4;
                }
            }
            b"co64" if body.len() >= 8 => {
                let count = u32::from_be_bytes(body[4..8].try_into().unwrap()) as usize;
                let mut p = 8;
                for _ in 0..count {
                    if p + 8 > body.len() {
                        break;
                    }
                    chunk_offsets.push(u64::from_be_bytes(body[p..p + 8].try_into().unwrap()));
                    p += 8;
                }
            }
            _ => {}
        }
    }

    if stsz_count == 0 || chunk_offsets.is_empty() || stsc.is_empty() {
        return;
    }

    // Build flat sample table for non-fragmented MP4.
    let mut stts_idx = 0usize;
    let mut stts_rem = stts.first().map_or(0, |t| t.0);
    let mut cur_dts = 0u64;
    let mut sample_idx = 0usize;
    out_samples.reserve(stsz_count.min(262_144));

    for (chunk_i, &chunk_off) in chunk_offsets.iter().enumerate() {
        let chunk_num = (chunk_i + 1) as u32;
        let spc = stsc
            .iter()
            .rev()
            .find(|&&(first, _)| first <= chunk_num)
            .map_or(1, |&(_, c)| c) as usize;
        let mut off = chunk_off;
        for _ in 0..spc {
            if sample_idx >= stsz_count {
                break;
            }
            let size = if stsz_default > 0 {
                stsz_default
            } else {
                *stsz_sizes.get(sample_idx).unwrap_or(&0)
            };
            out_samples.push(Mp4Sample {
                offset: off,
                size,
                dts: cur_dts,
            });
            off = off.saturating_add(u64::from(size));
            if let Some(&(_, delta)) = stts.get(stts_idx) {
                cur_dts = cur_dts.saturating_add(u64::from(delta));
                stts_rem = stts_rem.saturating_sub(1);
                if stts_rem == 0 {
                    stts_idx += 1;
                    stts_rem = stts.get(stts_idx).map_or(0, |t| t.0);
                }
            }
            sample_idx += 1;
        }
    }
}

/// Extract the raw `DecoderSpecificInfo` (ISO 14496-1 tag 0x05) bytes from an `esds` descriptor.
fn parse_esds_asc(buf: &[u8]) -> Vec<u8> {
    let mut pos = 0usize;
    while pos < buf.len() {
        let tag = buf[pos];
        pos += 1;
        let mut len = 0usize;
        for _ in 0..4 {
            if pos >= buf.len() {
                return Vec::new();
            }
            let b = buf[pos];
            pos += 1;
            len = (len << 7) | usize::from(b & 0x7F);
            if b & 0x80 == 0 {
                break;
            }
        }
        if pos + len > buf.len() {
            return Vec::new();
        }
        match tag {
            0x03 => {
                // ES_Descriptor: skip ES_ID (2) + flags (1) + optional fields
                if len < 3 {
                    return Vec::new();
                }
                let flags = buf[pos + 2];
                let mut skip = 3usize;
                if flags & 0x80 != 0 {
                    skip += 2;
                }
                if flags & 0x40 != 0 && pos + skip < buf.len() {
                    skip += 1 + usize::from(buf[pos + skip]);
                }
                if flags & 0x20 != 0 {
                    skip += 2;
                }
                pos += skip.min(len);
            }
            0x04 => {
                // DecoderConfigDescriptor: skip fixed 13 bytes
                pos += 13usize.min(len);
            }
            0x05 => {
                return buf[pos..pos + len].to_vec();
            }
            _ => {
                pos += len;
            }
        }
    }
    Vec::new()
}

fn parse_sidx(buf: &[u8], sidx_end_offset: u64) -> Vec<SidxSegment> {
    if buf.len() < 24 {
        return Vec::new();
    }
    let ver = buf[0];
    let timescale = u32::from_be_bytes(buf[8..12].try_into().unwrap());
    if timescale == 0 {
        return Vec::new();
    }
    let (ept, first_offset, mut pos) = if ver == 0 {
        let e = u64::from(u32::from_be_bytes(buf[12..16].try_into().unwrap()));
        let fo = u64::from(u32::from_be_bytes(buf[16..20].try_into().unwrap()));
        (e, fo, 20usize)
    } else {
        if buf.len() < 32 {
            return Vec::new();
        }
        let e = u64::from_be_bytes(buf[12..20].try_into().unwrap());
        let fo = u64::from_be_bytes(buf[20..28].try_into().unwrap());
        (e, fo, 28usize)
    };
    if pos + 4 > buf.len() {
        return Vec::new();
    }
    let ref_count = usize::from(u16::from_be_bytes([buf[pos + 2], buf[pos + 3]]));
    pos += 4;

    let mut out = Vec::with_capacity(ref_count);
    let mut cur_off = sidx_end_offset.saturating_add(first_offset);
    let mut cur_time = ept;

    for _ in 0..ref_count {
        if pos + 12 > buf.len() {
            break;
        }
        let w0 = u32::from_be_bytes(buf[pos..pos + 4].try_into().unwrap());
        let dur = u32::from_be_bytes(buf[pos + 4..pos + 8].try_into().unwrap());
        let ref_type = w0 >> 31;
        let ref_size = u64::from(w0 & 0x7FFF_FFFF);
        if ref_type == 0 {
            out.push(SidxSegment {
                offset: cur_off,
                start_secs: cur_time as f64 / f64::from(timescale),
                duration_secs: f64::from(dur) / f64::from(timescale),
            });
        }
        cur_off = cur_off.saturating_add(ref_size);
        cur_time = cur_time.saturating_add(u64::from(dur));
        pos += 12;
    }
    out
}

fn parse_moof(buf: &[u8], moof_start: u64, track: &Mp4TrackMeta) -> Vec<Mp4Sample> {
    let mut out = Vec::new();
    for (btype, body) in iter_boxes(buf) {
        if &btype != b"traf" {
            continue;
        }
        let mut tid = 0u32;
        let mut base_data_offset = moof_start;
        let mut def_dur = track.default_sample_duration;
        let mut def_sz = track.default_sample_size;
        let mut base_dts = 0u64;
        let mut truns: Vec<&[u8]> = Vec::new();

        for (ct, cb) in iter_boxes(body) {
            match &ct {
                b"tfhd" if cb.len() >= 8 => {
                    let flags = u32::from_be_bytes([0, cb[1], cb[2], cb[3]]);
                    tid = u32::from_be_bytes(cb[4..8].try_into().unwrap());
                    let mut p = 8usize;
                    if flags & 0x0000_0001 != 0 && p + 8 <= cb.len() {
                        base_data_offset = u64::from_be_bytes(cb[p..p + 8].try_into().unwrap());
                        p += 8;
                    }
                    if flags & 0x0000_0002 != 0 {
                        p += 4; // sample_description_index
                    }
                    if flags & 0x0000_0008 != 0 && p + 4 <= cb.len() {
                        def_dur = u32::from_be_bytes(cb[p..p + 4].try_into().unwrap());
                        p += 4;
                    }
                    if flags & 0x0000_0010 != 0 && p + 4 <= cb.len() {
                        def_sz = u32::from_be_bytes(cb[p..p + 4].try_into().unwrap());
                    }
                }
                b"tfdt" if cb.len() >= 8 => {
                    let ver = cb[0];
                    if ver == 1 && cb.len() >= 12 {
                        base_dts = u64::from_be_bytes(cb[4..12].try_into().unwrap());
                    } else if ver == 0 {
                        base_dts = u64::from(u32::from_be_bytes(cb[4..8].try_into().unwrap()));
                    }
                }
                b"trun" => truns.push(cb),
                _ => {}
            }
        }

        if tid != 0 && tid != track.track_id {
            continue;
        }

        let mut cur_dts = base_dts;
        let mut cur_off = base_data_offset;
        for tb in truns {
            if tb.len() < 8 {
                continue;
            }
            let flags = u32::from_be_bytes([0, tb[1], tb[2], tb[3]]);
            let count = u32::from_be_bytes(tb[4..8].try_into().unwrap()) as usize;
            let mut p = 8usize;
            if flags & 0x0000_0001 != 0 && p + 4 <= tb.len() {
                let data_off = i32::from_be_bytes(tb[p..p + 4].try_into().unwrap());
                cur_off = base_data_offset.saturating_add_signed(i64::from(data_off));
                p += 4;
            }
            if flags & 0x0000_0004 != 0 {
                p += 4; // first_sample_flags
            }
            let has_dur = flags & 0x0000_0100 != 0;
            let has_sz = flags & 0x0000_0200 != 0;
            let has_flags = flags & 0x0000_0400 != 0;
            let has_cto = flags & 0x0000_0800 != 0;

            out.reserve(count.min(16_384));
            for _ in 0..count {
                let dur = if has_dur && p + 4 <= tb.len() {
                    let v = u32::from_be_bytes(tb[p..p + 4].try_into().unwrap());
                    p += 4;
                    v
                } else {
                    def_dur
                };
                let sz = if has_sz && p + 4 <= tb.len() {
                    let v = u32::from_be_bytes(tb[p..p + 4].try_into().unwrap());
                    p += 4;
                    v
                } else {
                    def_sz
                };
                if has_flags {
                    p += 4;
                }
                if has_cto {
                    p += 4;
                }
                out.push(Mp4Sample {
                    offset: cur_off,
                    size: sz,
                    dts: cur_dts,
                });
                cur_off = cur_off.saturating_add(u64::from(sz));
                cur_dts = cur_dts.saturating_add(u64::from(dur));
            }
        }
    }
    out
}

#[cfg(test)]
#[allow(
    clippy::similar_names,
    clippy::cast_possible_wrap,
    clippy::unreadable_literal
)]
mod tests {
    use super::*;
    use std::io::Cursor;

    fn ebml_vint_size(val: usize) -> Vec<u8> {
        if val < 0x7F {
            vec![0x80 | (val as u8)]
        } else if val < 0x3FFF {
            vec![0x40 | ((val >> 8) as u8), (val & 0xFF) as u8]
        } else {
            vec![
                0x20 | ((val >> 16) as u8),
                ((val >> 8) & 0xFF) as u8,
                (val & 0xFF) as u8,
            ]
        }
    }

    fn ebml_elem(id: u32, payload: &[u8]) -> Vec<u8> {
        let mut out = Vec::new();
        if id > 0x00FF_FFFF {
            out.extend_from_slice(&id.to_be_bytes());
        } else if id > 0xFFFF {
            out.extend_from_slice(&id.to_be_bytes()[1..]);
        } else if id > 0xFF {
            out.extend_from_slice(&id.to_be_bytes()[2..]);
        } else {
            out.push(id as u8);
        }
        out.extend_from_slice(&ebml_vint_size(payload.len()));
        out.extend_from_slice(payload);
        out
    }

    fn ebml_uint(id: u32, val: u64) -> Vec<u8> {
        let bytes = val.to_be_bytes();
        let first_nz = bytes.iter().position(|&b| b != 0).unwrap_or(7);
        ebml_elem(id, &bytes[first_nz..])
    }

    fn build_synthetic_webm(with_cues: bool) -> Vec<u8> {
        let ebml_hdr = ebml_elem(ID_EBML, &ebml_elem(0x4282, b"webm"));

        // Info: TimecodeScale=1_000_000 (1ms), Duration=4000.0 (4s)
        let mut info_body = Vec::new();
        info_body.extend_from_slice(&ebml_uint(0x2AD7B1, 1_000_000));
        info_body.extend_from_slice(&ebml_elem(0x4489, &4000.0_f64.to_be_bytes()));
        let info = ebml_elem(ID_INFO, &info_body);

        // Tracks: TrackNumber=1, TrackType=2 (audio), CodecID=A_OPUS, OpusHead(pre_skip=312)
        let mut opus_head = Vec::from(&b"OpusHead"[..]);
        opus_head.push(1); // version
        opus_head.push(2); // channels
        opus_head.extend_from_slice(&312u16.to_le_bytes()); // pre_skip
        opus_head.extend_from_slice(&48_000u32.to_le_bytes()); // input rate
        opus_head.extend_from_slice(&[0, 0, 0]);
        let audio = ebml_elem(0xE1, &ebml_elem(0xB5, &48_000.0_f64.to_be_bytes()));
        let mut te_body = Vec::new();
        te_body.extend_from_slice(&ebml_uint(0xD7, 1));
        te_body.extend_from_slice(&ebml_uint(0x83, 2));
        te_body.extend_from_slice(&ebml_elem(0x86, b"A_OPUS"));
        te_body.extend_from_slice(&ebml_elem(0x63A2, &opus_head));
        te_body.extend_from_slice(&audio);
        let tracks = ebml_elem(ID_TRACKS, &ebml_elem(0xAE, &te_body));

        // Cluster 1 (ts=0): unlaced + Xiph lacing (3 frames) + Fixed lacing (2 frames)
        let sb_plain = {
            let mut b = vec![0x81, 0x00, 0x00, 0x00]; // track=1, rel_ts=0, flags=no lacing
            b.extend_from_slice(b"F0");
            ebml_elem(0xA3, &b)
        };
        let sb_xiph = {
            // flags = 0x02 (Xiph lacing), num_frames-1 = 2, sizes: 3, 2, (remainder=4)
            let mut b = vec![0x81, 0x00, 0x14, 0x02, 2, 3, 2];
            b.extend_from_slice(b"F1aF2F333");
            ebml_elem(0xA3, &b)
        };
        let sb_fixed = {
            // flags = 0x04 (Fixed lacing), num_frames-1 = 1, 2 frames of 3 bytes each
            let mut b = vec![0x81, 0x00, 0x28, 0x04, 1];
            b.extend_from_slice(b"F44F55");
            ebml_elem(0xA3, &b)
        };
        let mut c1_body = Vec::new();
        c1_body.extend_from_slice(&ebml_uint(0xE7, 0));
        c1_body.extend_from_slice(&sb_plain);
        c1_body.extend_from_slice(&sb_xiph);
        c1_body.extend_from_slice(&sb_fixed);
        let cluster1 = ebml_elem(ID_CLUSTER, &c1_body);

        // Cluster 2 (ts=2000ms): EBML lacing (3 frames: sizes 4, 2 (delta=-2), 5 (remainder))
        let sb_ebml = {
            // EBML lacing: first size = 4 (VINT 0x84), second delta = -2 -> signed VINT: 63 + (-2) = 61 = 0xBD
            let mut b = vec![0x81, 0x00, 0x00, 0x06, 2, 0x84, 0xBD];
            b.extend_from_slice(b"F666F7F8888");
            ebml_elem(0xA3, &b)
        };
        let mut c2_body = Vec::new();
        c2_body.extend_from_slice(&ebml_uint(0xE7, 2000));
        c2_body.extend_from_slice(&sb_ebml);
        let cluster2 = ebml_elem(ID_CLUSTER, &c2_body);

        let mut seg_body = Vec::new();
        if with_cues {
            // Compute SeekHead placeholder size with fixed 2-byte cue offset (pad via SeekPos).
            let make_seek_head = |cues_off: u64| {
                let mut sk = Vec::new();
                sk.extend_from_slice(&ebml_elem(ID_SEEK_ID, &ID_CUES.to_be_bytes()));
                sk.extend_from_slice(&ebml_elem(ID_SEEK_POS, &(cues_off as u16).to_be_bytes()));
                ebml_elem(ID_SEEK_HEAD, &ebml_elem(ID_SEEK, &sk))
            };
            let sh_len = make_seek_head(0).len();
            let c1_off = (sh_len + info.len() + tracks.len()) as u64;
            let c2_off = c1_off + cluster1.len() as u64;
            let cues_off = c2_off + cluster2.len() as u64;
            let seek_head = make_seek_head(cues_off);
            assert_eq!(seek_head.len(), sh_len);

            let cue_point = |ts: u64, off: u64| {
                let mut pos = Vec::new();
                pos.extend_from_slice(&ebml_uint(0xF7, 1));
                pos.extend_from_slice(&ebml_uint(0xF1, off));
                let mut cp = Vec::new();
                cp.extend_from_slice(&ebml_uint(0xB3, ts));
                cp.extend_from_slice(&ebml_elem(0xB7, &pos));
                ebml_elem(0xBB, &cp)
            };
            let mut cues_body = Vec::new();
            cues_body.extend_from_slice(&cue_point(0, c1_off));
            cues_body.extend_from_slice(&cue_point(2000, c2_off));
            let cues = ebml_elem(ID_CUES, &cues_body);

            seg_body.extend_from_slice(&seek_head);
            seg_body.extend_from_slice(&info);
            seg_body.extend_from_slice(&tracks);
            seg_body.extend_from_slice(&cluster1);
            seg_body.extend_from_slice(&cluster2);
            seg_body.extend_from_slice(&cues);
        } else {
            seg_body.extend_from_slice(&info);
            seg_body.extend_from_slice(&tracks);
            seg_body.extend_from_slice(&cluster1);
            seg_body.extend_from_slice(&cluster2);
        }

        let mut file = ebml_hdr;
        file.extend_from_slice(&ebml_elem(ID_SEGMENT, &seg_body));
        file
    }

    #[test]
    fn webm_synthetic_lacing_cues_and_no_cues_seek() {
        let expected: Vec<&[u8]> = vec![
            b"F0", b"F1a", b"F2", b"F333", b"F44", b"F55", b"F666", b"F7", b"F8888",
        ];

        for with_cues in [true, false] {
            let data = build_synthetic_webm(with_cues);
            let mut demux = Demuxer::open(Box::new(Cursor::new(data))).unwrap();
            assert_eq!(demux.info().codec, AudioCodec::Opus { pre_skip: 312 });
            assert_eq!(demux.info().sample_rate, 48_000);
            assert!((demux.info().duration_secs - 4.0).abs() < 0.01);

            let mut frames = Vec::new();
            while let Some(pkt) = demux.next_packet().unwrap() {
                frames.push(pkt.data);
            }
            assert_eq!(frames, expected, "with_cues={with_cues}");

            let landed = demux.seek(2.0).unwrap();
            assert!(
                (landed - 2.0).abs() < 0.05,
                "with_cues={with_cues}, landed={landed}"
            );
            let mut after = Vec::new();
            while let Some(pkt) = demux.next_packet().unwrap() {
                after.push(pkt.data);
            }
            assert_eq!(
                after,
                vec![b"F666".to_vec(), b"F7".to_vec(), b"F8888".to_vec()],
                "with_cues={with_cues}"
            );
        }
    }

    fn mp4_box(fourcc: [u8; 4], payload: &[u8]) -> Vec<u8> {
        let sz = (8 + payload.len()) as u32;
        let mut out = Vec::with_capacity(sz as usize);
        out.extend_from_slice(&sz.to_be_bytes());
        out.extend_from_slice(&fourcc);
        out.extend_from_slice(payload);
        out
    }

    fn mp4_fullbox(fourcc: [u8; 4], ver: u8, flags: u32, payload: &[u8]) -> Vec<u8> {
        let mut body = Vec::with_capacity(4 + payload.len());
        body.push(ver);
        body.push(((flags >> 16) & 0xFF) as u8);
        body.push(((flags >> 8) & 0xFF) as u8);
        body.push((flags & 0xFF) as u8);
        body.extend_from_slice(payload);
        mp4_box(fourcc, &body)
    }

    #[test]
    fn mp4_synthetic_non_fragmented_stbl_aac() {
        let ftyp = mp4_box(*b"ftyp", b"M4A \x00\x00\x00\x00M4A isom");

        // mvhd: timescale=44100, duration=4096 (4 samples * 1024)
        let mut mvhd_body = vec![0u8; 16];
        mvhd_body[8..12].copy_from_slice(&44_100u32.to_be_bytes());
        mvhd_body[12..16].copy_from_slice(&4096u32.to_be_bytes());
        let mvhd = mp4_fullbox(*b"mvhd", 0, 0, &mvhd_body);

        // tkhd: track_id=1
        let mut tkhd_body = vec![0u8; 16];
        tkhd_body[8..12].copy_from_slice(&1u32.to_be_bytes());
        let tkhd = mp4_fullbox(*b"tkhd", 0, 1, &tkhd_body);

        // mdhd: timescale=44100, duration=4096
        let mut mdhd_body = vec![0u8; 16];
        mdhd_body[8..12].copy_from_slice(&44_100u32.to_be_bytes());
        mdhd_body[12..16].copy_from_slice(&4096u32.to_be_bytes());
        let mdhd = mp4_fullbox(*b"mdhd", 0, 0, &mdhd_body);

        // hdlr: soun
        let mut hdlr_body = vec![0u8; 12];
        hdlr_body[4..8].copy_from_slice(b"soun");
        let hdlr = mp4_fullbox(*b"hdlr", 0, 0, &hdlr_body);

        // esds with DecoderSpecificInfo tag 0x05 containing 2-byte AAC-LC 44.1kHz stereo ASC [0x12, 0x10]
        let esds_payload: &[u8] = &[
            0x03, 0x16, 0x00, 0x01, 0x00, // ES_Descriptor (len 22: 3 + 2 + 17)
            0x04, 0x11, 0x40, 0x15, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
            0x00, // DecoderConfigDescriptor (13 fixed bytes + 4-byte DSI = 17)
            0x05, 0x02, 0x12, 0x10, // DecoderSpecificInfo
        ];
        let esds = mp4_fullbox(*b"esds", 0, 0, esds_payload);
        let mut mp4a_body = vec![0u8; 28];
        mp4a_body[16..18].copy_from_slice(&2u16.to_be_bytes()); // channels
        mp4a_body[24..26].copy_from_slice(&44_100u16.to_be_bytes()); // sample rate (16.16)
        mp4a_body.extend_from_slice(&esds);
        let mp4a = mp4_box(*b"mp4a", &mp4a_body);
        let mut stsd_body = Vec::new();
        stsd_body.extend_from_slice(&1u32.to_be_bytes());
        stsd_body.extend_from_slice(&mp4a);
        let stsd = mp4_fullbox(*b"stsd", 0, 0, &stsd_body);

        // stts: 4 samples of 1024 ticks each
        let mut stts_body = Vec::new();
        stts_body.extend_from_slice(&1u32.to_be_bytes());
        stts_body.extend_from_slice(&4u32.to_be_bytes());
        stts_body.extend_from_slice(&1024u32.to_be_bytes());
        let stts = mp4_fullbox(*b"stts", 0, 0, &stts_body);

        // stsc: 1 entry (first_chunk=1, samples_per_chunk=4, sdi=1)
        let mut stsc_body = Vec::new();
        stsc_body.extend_from_slice(&1u32.to_be_bytes());
        stsc_body.extend_from_slice(&1u32.to_be_bytes());
        stsc_body.extend_from_slice(&4u32.to_be_bytes());
        stsc_body.extend_from_slice(&1u32.to_be_bytes());
        let stsc = mp4_fullbox(*b"stsc", 0, 0, &stsc_body);

        // stsz: sizes [3, 4, 2, 5]
        let mut stsz_body = Vec::new();
        stsz_body.extend_from_slice(&0u32.to_be_bytes());
        stsz_body.extend_from_slice(&4u32.to_be_bytes());
        for sz in [3u32, 4, 2, 5] {
            stsz_body.extend_from_slice(&sz.to_be_bytes());
        }
        let stsz = mp4_fullbox(*b"stsz", 0, 0, &stsz_body);

        let build_moov = |mdat_data_off: u32| {
            let mut stco_body = Vec::new();
            stco_body.extend_from_slice(&1u32.to_be_bytes());
            stco_body.extend_from_slice(&mdat_data_off.to_be_bytes());
            let stco = mp4_fullbox(*b"stco", 0, 0, &stco_body);
            let mut stbl_body = Vec::new();
            for b in [&stsd, &stts, &stsc, &stsz, &stco] {
                stbl_body.extend_from_slice(b);
            }
            let minf = mp4_box(*b"minf", &mp4_box(*b"stbl", &stbl_body));
            let mut mdia_body = Vec::new();
            mdia_body.extend_from_slice(&mdhd);
            mdia_body.extend_from_slice(&hdlr);
            mdia_body.extend_from_slice(&minf);
            let mut trak_body = Vec::new();
            trak_body.extend_from_slice(&tkhd);
            trak_body.extend_from_slice(&mp4_box(*b"mdia", &mdia_body));
            let mut moov_body = Vec::new();
            moov_body.extend_from_slice(&mvhd);
            moov_body.extend_from_slice(&mp4_box(*b"trak", &trak_body));
            mp4_box(*b"moov", &moov_body)
        };

        let moov_len = build_moov(0).len();
        let mdat_data_off = (ftyp.len() + moov_len + 8) as u32;
        let moov = build_moov(mdat_data_off);
        let mdat = mp4_box(*b"mdat", b"AAABBBBCCDDDDD");

        let mut file = ftyp;
        file.extend_from_slice(&moov);
        file.extend_from_slice(&mdat);

        let mut demux = Demuxer::open(Box::new(Cursor::new(file))).unwrap();
        assert_eq!(
            demux.info().codec,
            AudioCodec::Aac {
                audio_specific_config: vec![0x12, 0x10]
            }
        );
        assert_eq!(demux.info().sample_rate, 44_100);

        let mut got = Vec::new();
        while let Some(p) = demux.next_packet().unwrap() {
            got.push(p.data);
        }
        assert_eq!(
            got,
            vec![
                b"AAA".to_vec(),
                b"BBBB".to_vec(),
                b"CC".to_vec(),
                b"DDDDD".to_vec()
            ]
        );

        let landed = demux.seek(2048.0 / 44_100.0).unwrap();
        assert!((landed - 2048.0 / 44_100.0).abs() < 0.005);
        assert_eq!(demux.next_packet().unwrap().unwrap().data, b"CC");
    }

    #[test]
    fn mp4_synthetic_fragmented_dash_sidx_opus_dops() {
        let ftyp = mp4_box(*b"ftyp", b"dash\x00\x00\x00\x00iso6mp41");

        // mvhd: timescale=48000, duration=96000 (2s)
        let mut mvhd_body = vec![0u8; 16];
        mvhd_body[8..12].copy_from_slice(&48_000u32.to_be_bytes());
        mvhd_body[12..16].copy_from_slice(&96_000u32.to_be_bytes());
        let mvhd = mp4_fullbox(*b"mvhd", 0, 0, &mvhd_body);

        let mut tkhd_body = vec![0u8; 16];
        tkhd_body[8..12].copy_from_slice(&1u32.to_be_bytes());
        let tkhd = mp4_fullbox(*b"tkhd", 0, 1, &tkhd_body);

        let mut mdhd_body = vec![0u8; 16];
        mdhd_body[8..12].copy_from_slice(&48_000u32.to_be_bytes());
        mdhd_body[12..16].copy_from_slice(&96_000u32.to_be_bytes());
        let mdhd = mp4_fullbox(*b"mdhd", 0, 0, &mdhd_body);

        let mut hdlr_body = vec![0u8; 12];
        hdlr_body[4..8].copy_from_slice(b"soun");
        let hdlr = mp4_fullbox(*b"hdlr", 0, 0, &hdlr_body);

        // Opus sample entry with dOps box (version=0, ch=2, pre_skip=384)
        let mut dops_body = vec![0u8; 11];
        dops_body[0] = 0;
        dops_body[1] = 2;
        dops_body[2..4].copy_from_slice(&384u16.to_be_bytes());
        dops_body[4..8].copy_from_slice(&48_000u32.to_be_bytes());
        let dops = mp4_box(*b"dOps", &dops_body);
        let mut opus_body = vec![0u8; 28];
        opus_body[16..18].copy_from_slice(&2u16.to_be_bytes());
        opus_body[24..26].copy_from_slice(&48_000u16.to_be_bytes());
        opus_body.extend_from_slice(&dops);
        let opus_entry = mp4_box(*b"Opus", &opus_body);
        let mut stsd_body = Vec::new();
        stsd_body.extend_from_slice(&1u32.to_be_bytes());
        stsd_body.extend_from_slice(&opus_entry);
        let stsd = mp4_fullbox(*b"stsd", 0, 0, &stsd_body);

        let stbl = mp4_box(*b"stbl", &stsd);
        let minf = mp4_box(*b"minf", &stbl);
        let mut mdia_body = Vec::new();
        mdia_body.extend_from_slice(&mdhd);
        mdia_body.extend_from_slice(&hdlr);
        mdia_body.extend_from_slice(&minf);
        let mut trak_body = Vec::new();
        trak_body.extend_from_slice(&tkhd);
        trak_body.extend_from_slice(&mp4_box(*b"mdia", &mdia_body));

        let mut trex_body = Vec::new();
        trex_body.extend_from_slice(&1u32.to_be_bytes()); // track_id
        trex_body.extend_from_slice(&1u32.to_be_bytes()); // default_sdi
        trex_body.extend_from_slice(&48_000u32.to_be_bytes()); // default_dur = 1s
        trex_body.extend_from_slice(&0u32.to_be_bytes());
        trex_body.extend_from_slice(&0u32.to_be_bytes());
        let mvex = mp4_box(*b"mvex", &mp4_fullbox(*b"trex", 0, 0, &trex_body));

        let mut moov_body = Vec::new();
        moov_body.extend_from_slice(&mvhd);
        moov_body.extend_from_slice(&mp4_box(*b"trak", &trak_body));
        moov_body.extend_from_slice(&mvex);
        let moov = mp4_box(*b"moov", &moov_body);

        let make_frag = |base_dts: u32, payload: &[u8]| {
            let tfhd = mp4_fullbox(*b"tfhd", 0, 0x020000, &1u32.to_be_bytes()); // default-base-is-moof
            let tfdt = mp4_fullbox(*b"tfdt", 0, 0, &base_dts.to_be_bytes());
            let build_moof = |data_off: i32| {
                let mut trun_body = Vec::new();
                trun_body.extend_from_slice(&1u32.to_be_bytes()); // sample count = 1
                trun_body.extend_from_slice(&data_off.to_be_bytes());
                trun_body.extend_from_slice(&(payload.len() as u32).to_be_bytes());
                let trun = mp4_fullbox(*b"trun", 0, 0x000201, &trun_body); // data_offset + sample_size
                let mut traf_body = Vec::new();
                traf_body.extend_from_slice(&tfhd);
                traf_body.extend_from_slice(&tfdt);
                traf_body.extend_from_slice(&trun);
                mp4_box(*b"moof", &mp4_box(*b"traf", &traf_body))
            };
            let moof_len = build_moof(0).len();
            let moof = build_moof((moof_len + 8) as i32);
            let mdat = mp4_box(*b"mdat", payload);
            let mut out = moof;
            out.extend_from_slice(&mdat);
            out
        };

        let frag1 = make_frag(0, b"FRAG1");
        let frag2 = make_frag(48_000, b"FRAG22");

        // sidx referencing frag1 and frag2
        let mut sidx_body = Vec::new();
        sidx_body.extend_from_slice(&1u32.to_be_bytes()); // ref_id
        sidx_body.extend_from_slice(&48_000u32.to_be_bytes()); // timescale
        sidx_body.extend_from_slice(&0u32.to_be_bytes()); // earliest_pts
        sidx_body.extend_from_slice(&0u32.to_be_bytes()); // first_offset
        sidx_body.extend_from_slice(&0u16.to_be_bytes()); // reserved
        sidx_body.extend_from_slice(&2u16.to_be_bytes()); // reference_count
        for (sz, dur) in [
            (frag1.len() as u32, 48_000u32),
            (frag2.len() as u32, 48_000u32),
        ] {
            sidx_body.extend_from_slice(&sz.to_be_bytes());
            sidx_body.extend_from_slice(&dur.to_be_bytes());
            sidx_body.extend_from_slice(&0u32.to_be_bytes());
        }
        let sidx = mp4_fullbox(*b"sidx", 0, 0, &sidx_body);

        let mut file = ftyp;
        file.extend_from_slice(&moov);
        file.extend_from_slice(&sidx);
        file.extend_from_slice(&frag1);
        file.extend_from_slice(&frag2);

        let mut demux = Demuxer::open(Box::new(Cursor::new(file))).unwrap();
        assert_eq!(demux.info().codec, AudioCodec::Opus { pre_skip: 384 });
        assert_eq!(demux.info().sample_rate, 48_000);
        assert_eq!(demux.next_packet().unwrap().unwrap().data, b"FRAG1");
        assert_eq!(demux.next_packet().unwrap().unwrap().data, b"FRAG22");
        assert!(demux.next_packet().unwrap().is_none());

        let landed = demux.seek(1.0).unwrap();
        assert!((landed - 1.0).abs() < 0.01);
        assert_eq!(demux.next_packet().unwrap().unwrap().data, b"FRAG22");
    }
}
