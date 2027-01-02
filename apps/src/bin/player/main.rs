//! Native media player: audio (WAV/AIFF/AU/MP3/FLAC) through the HDA
//! playback ring (SYS_AUDIO) and video/images through the imgview decoders
//! (AVI/MJPEG, GIF, ...). Controls: play/pause, seek, volume, mute, playback
//! speed, external SRT/VTT subtitles auto-loaded next to the media file.

#![no_std]
#![no_main]

use novus_apps::player::{self, AudioCodec, AudioInfo, Resampler, SubtitleTrack};
use novus_apps::{fs, ipc, launch, openwith, sinfo, sys, ui, wm};

const INPUT_CAP: usize = 8 * 1024 * 1024;
const WORK_CAP: usize = 2 * 1024 * 1024;
const PIXEL_CAP: usize = 512 * 320;
const FLAC_ARENA_CAP: usize = 512 * 1024;
const SUB_CAP: usize = 256 * 1024;

const INPUT_VA: u64 = 0x1000_0000; /* input + work: 10 MiB span */
const PIXEL_VA: u64 = 0x1200_0000;
const FLAC_VA: u64 = 0x1400_0000;
const SUB_VA: u64 = 0x1500_0000;

const CW: i16 = 512;
const CH: i16 = 434;
const MEDIA_TOP: i16 = 54;
const MEDIA_H: i16 = 320;
const INFO_Y: i16 = 22;
const HINT_Y: i16 = 38;
const PROGRESS_Y: i16 = 380;
const BUTTON_Y: i16 = 394;
const BUTTON_H: i16 = 26;

const BTN_PLAY: (i16, i16, i16, i16) = (8, BUTTON_Y, 72, BUTTON_H);
const BTN_VOL_DOWN: (i16, i16, i16, i16) = (86, BUTTON_Y, 30, BUTTON_H);
const BTN_VOL_UP: (i16, i16, i16, i16) = (122, BUTTON_Y, 30, BUTTON_H);
const BTN_SPEED: (i16, i16, i16, i16) = (158, BUTTON_Y, 100, BUTTON_H);
const BTN_CC: (i16, i16, i16, i16) = (264, BUTTON_Y, 78, BUTTON_H);
const BTN_MUTE: (i16, i16, i16, i16) = (348, BUTTON_Y, 62, BUTTON_H);

const CACHE_FRAMES: usize = 4096;
const CACHE_CAP_FRAMES: usize = CACHE_FRAMES + 1;
const MAX_PENDING_FRAMES: usize = 512;
const SLOT_POLL_TICKS: u32 = 25;

const KIND_ANIM: u32 = 1;
const KIND_VIDEO: u32 = 2;

/* Fixed address cache/pending send buffers live in .bss so State stays small
 * on the application stack. Only the main task ever touches them. */
static mut CACHE: [i16; CACHE_CAP_FRAMES * 2] = [0; CACHE_CAP_FRAMES * 2];
static mut PENDING: [i16; MAX_PENDING_FRAMES * 2] = [0; MAX_PENDING_FRAMES * 2];

extern "C" {
    fn imgview_media_info(file: *const u8, len: u32, frames: *mut u32,
                          delay_ms: *mut u32, width: *mut u32, height: *mut u32,
                          kind: *mut u32, fmt: *mut u32) -> i32;
    fn imgview_media_decode_at(file: *const u8, len: u32, frame: u32,
                               work: *mut u8, work_size: u32,
                               pixels: *mut u32, pixel_cap: u32,
                               dims: *mut u32, delay_ms: *mut u32) -> i32;
    fn player_codec_set_arena(buf: *mut u8, len: u32);
    fn player_mp3_open(data: *const u8, len: u32, rate: *mut u32,
                       channels: *mut u32, total_frames: *mut u64) -> i32;
    fn player_mp3_read(out_stereo: *mut i16, max_frames: u32) -> i32;
    fn player_mp3_seek(target_frame: u64, rate: *mut u32, channels: *mut u32) -> i32;
    fn player_mp3_close();
    fn player_flac_open(data: *const u8, len: u32, rate: *mut u32,
                        channels: *mut u32, total_frames: *mut u64) -> i32;
    fn player_flac_read(out_stereo: *mut i16, max_frames: u32) -> i32;
    fn player_flac_seek(frame: u64) -> i32;
    fn player_flac_close();
}

fn buffer(size: usize, va: u64) -> Option<u32> {
    let handle = sys::vmem_alloc(size as u32, 0);
    if handle == 0 || sys::vmem_map(handle, va, sys::VM_PROT_USER | sys::VM_PROT_WRITE) < 0 {
        return None;
    }
    Some(handle)
}

fn cache_slice() -> &'static mut [i16] {
    unsafe { core::slice::from_raw_parts_mut(core::ptr::addr_of_mut!(CACHE) as *mut i16, CACHE_CAP_FRAMES * 2) }
}

fn pending_slice() -> &'static mut [i16] {
    unsafe { core::slice::from_raw_parts_mut(core::ptr::addr_of_mut!(PENDING) as *mut i16, MAX_PENDING_FRAMES * 2) }
}

fn sub_slice(len: usize) -> &'static [u8] {
    unsafe { core::slice::from_raw_parts(SUB_VA as *const u8, len.min(SUB_CAP)) }
}

#[derive(Clone, Copy)]
struct Visual {
    len: u32,
    frames: u32,
    frame: u32,
    delay_ms: u32,
    width: u32,
    height: u32,
    kind: u32,
    fmt: u32,
    dims: [u32; 2],
    pos_us: u64,
}

struct AudioState {
    info: AudioInfo,
    backend: u8, /* 0 = PCM (WAV/AIFF/AU), 1 = MP3, 2 = FLAC */
    rate: u32,
    channels: u16,
    total_frames: u64,
    resampler: Resampler,
    cache_start: u64,
    cache_frames: usize,
    decoded_next: u64,
    pending_frames: usize,
    acc_us: u64,
    last_pump_us: u64,
    hw_open: bool,
    device_ok: bool,
    ended: bool,
}

struct State {
    visual: Option<Visual>,
    audio: Option<AudioState>,
    playing: bool,
    speed_idx: usize,
    volume: u8,
    muted: bool,
    subtitle: SubtitleTrack,
    sub_len: u32,
    sub_enabled: bool,
    sub_loaded: bool,
    error: Option<&'static str>,
}

impl State {
    fn new() -> Self {
        State {
            visual: None,
            audio: None,
            playing: false,
            speed_idx: player::DEFAULT_SPEED,
            volume: 80,
            muted: false,
            subtitle: SubtitleTrack::empty(),
            sub_len: 0,
            sub_enabled: true,
            sub_loaded: false,
            error: None,
        }
    }
    fn has_media(&self) -> bool { self.visual.is_some() || self.audio.is_some() }

    fn total_ms(&self) -> u64 {
        if let Some(a) = &self.audio {
            if a.rate == 0 { return 0; }
            return (a.total_frames.saturating_mul(1000)) / a.rate as u64;
        }
        if let Some(v) = &self.visual {
            return v.frames as u64 * v.delay_ms.max(1) as u64;
        }
        0
    }

    fn position_ms(&self) -> u64 {
        if let Some(a) = &self.audio {
            let p = a.resampler.position_ms(a.rate);
            return p.min(self.total_ms());
        }
        if let Some(v) = &self.visual {
            return (v.pos_us / 1000).min(self.total_ms());
        }
        0
    }
}

fn read_media(path: &str, dst: &mut [u8]) -> Result<usize, &'static str> {
    if !path.starts_with('/') {
        return Err("请输入绝对路径 / Enter an absolute path");
    }
    let stat = fs::stat(path).filter(|s| s.mode == fs::MODE_FILE)
        .ok_or("无法打开文件 / Cannot open file")?;
    if stat.size == 0 || stat.size > dst.len() as u64 {
        return Err("文件过大或为空（上限 8 MiB）");
    }
    let fd = fs::open(path, false).ok_or("无法打开文件 / Cannot open file")?;
    let result = (|| {
        let mut n = 0usize;
        let size = stat.size as usize;
        while n < size {
            let end = (n + 4096).min(size);
            let got = fs::read(fd, &mut dst[n..end]);
            if got <= 0 {
                return Err("读取文件失败 / Cannot read file");
            }
            n += got as usize;
        }
        Ok(n)
    })();
    fs::close(fd);
    result
}

fn read_optional(path: &str, dst: &mut [u8]) -> Option<usize> {
    let stat = fs::stat(path).filter(|s| s.mode == fs::MODE_FILE)?;
    if stat.size == 0 || stat.size > dst.len() as u64 { return None; }
    let fd = fs::open(path, false)?;
    let size = stat.size as usize;
    let mut n = 0usize;
    while n < size {
        let end = (n + 4096).min(size);
        let got = fs::read(fd, &mut dst[n..end]);
        if got <= 0 { fs::close(fd); return None; }
        n += got as usize;
    }
    fs::close(fd);
    Some(n)
}

fn format_name(fmt: u32) -> &'static str {
    match fmt {
        1 => "JPEG", 2 => "GIF", 3 => "PNG", 4 => "BMP", 5 => "PNM",
        6 => "TGA", 7 => "QOI", 8 => "AVI/MJPEG", 9 => "MJPEG", 10 => "ICO",
        _ => "VIDEO",
    }
}

fn codec_name(c: AudioCodec) -> &'static str {
    match c {
        AudioCodec::Wav => "WAV",
        AudioCodec::Aiff => "AIFF",
        AudioCodec::Au => "AU",
        AudioCodec::Mp3 => "MP3",
        AudioCodec::Flac => "FLAC",
    }
}

struct Line {
    buf: [u8; 160],
    n: usize,
}

impl Line {
    fn new() -> Self { Line { buf: [0; 160], n: 0 } }
    fn s(&mut self, text: &str) {
        for &b in text.as_bytes() {
            if self.n < self.buf.len() { self.buf[self.n] = b; self.n += 1; }
        }
    }
    fn u(&mut self, mut v: u64) {
        let mut tmp = [0u8; 20];
        let mut k = 0usize;
        if v == 0 { self.s("0"); return; }
        while v > 0 && k < tmp.len() { tmp[k] = b'0' + (v % 10) as u8; v /= 10; k += 1; }
        while k > 0 { k -= 1; if self.n < self.buf.len() { self.buf[self.n] = tmp[k]; self.n += 1; } }
    }
    fn time(&mut self, ms: u64) {
        let mut tb = [0u8; 16];
        let n = player::format_time(ms, &mut tb);
        if let Ok(s) = core::str::from_utf8(&tb[..n]) { self.s(s); }
    }
    fn str(&self) -> &str { core::str::from_utf8(&self.buf[..self.n]).unwrap_or("") }
}

fn render_visual(win: &wm::Win, pixel: u32, v: &mut Visual) -> Result<(), &'static str> {
    let mut dims = [0u32; 2];
    let mut delay = 0u32;
    let rc = unsafe {
        imgview_media_decode_at(INPUT_VA as *const u8, v.len, v.frame,
                                (INPUT_VA as usize + INPUT_CAP) as *mut u8,
                                WORK_CAP as u32, pixel as *mut u32,
                                PIXEL_CAP as u32, dims.as_mut_ptr(), &mut delay)
    };
    if rc != 0 {
        return Err("无法在媒体限制内解码此文件");
    }
    if dims != v.dims {
        if !win.surface_fit(pixel, MEDIA_TOP as i32, dims[0], dims[1]) {
            return Err("无法显示媒体画面");
        }
        v.dims = dims;
    }
    if delay != 0 {
        v.delay_ms = delay;
    }
    Ok(())
}

fn stop_audio_hw(a: &mut AudioState) {
    if a.hw_open {
        sys::audio_close();
        a.hw_open = false;
    }
    a.pending_frames = 0;
}

fn start_audio_hw(a: &mut AudioState, now_us: u64) {
    if a.hw_open {
        sys::audio_pause(false);
    } else if sys::audio_open() >= 0 {
        a.hw_open = true;
        a.device_ok = true;
    } else {
        a.hw_open = false;
        a.device_ok = false;
    }
    a.last_pump_us = now_us;
    a.acc_us = 0;
}

fn close_audio(st: &mut State) {
    if let Some(a) = st.audio.as_mut() {
        stop_audio_hw(a);
        match a.backend {
            1 => unsafe { player_mp3_close(); },
            2 => unsafe { player_flac_close(); },
            _ => {}
        }
    }
    st.audio = None;
}

fn close_media(st: &mut State, win: &wm::Win) {
    if st.audio.is_some() {
        close_audio(st);
    }
    if st.visual.is_some() {
        win.surface_destroy();
        st.visual = None;
    }
    st.playing = false;
    st.subtitle = SubtitleTrack::empty();
    st.sub_len = 0;
    st.sub_loaded = false;
    st.sub_enabled = true;
}

fn open_audio(info: AudioInfo, data: &[u8], st: &mut State) -> Result<(), &'static str> {
    let mut rate = info.rate;
    let mut channels_u32 = info.channels as u32;
    let mut total = info.total_frames;
    let mut backend = 0u8;
    match info.codec {
        AudioCodec::Wav | AudioCodec::Aiff | AudioCodec::Au => {}
        AudioCodec::Mp3 => {
            let rc = unsafe {
                player_mp3_open(data.as_ptr(), data.len() as u32, &mut rate, &mut channels_u32, &mut total)
            };
            if rc != 0 { return Err("MP3 解码器无法打开此文件"); }
            backend = 1;
        }
        AudioCodec::Flac => {
            let rc = unsafe {
                player_flac_open(data.as_ptr(), data.len() as u32, &mut rate, &mut channels_u32, &mut total)
            };
            if rc != 0 { return Err("FLAC 解码失败（文件损坏或内存不足）"); }
            backend = 2;
        }
    }
    let channels = channels_u32.min(u16::MAX as u32) as u16;
    if rate == 0 { rate = info.rate.max(8000); }
    if total == 0 { total = info.total_frames; }
    let now = sys::monotonic_us();
    let mut a = AudioState {
        info,
        backend,
        rate,
        channels,
        total_frames: total,
        resampler: Resampler::new(),
        cache_start: 0,
        cache_frames: 0,
        decoded_next: 0,
        pending_frames: 0,
        acc_us: 0,
        last_pump_us: now,
        hw_open: false,
        device_ok: false,
        ended: false,
    };
    a.resampler.set_speed(player::SPEEDS[st.speed_idx]);
    if sys::audio_open() >= 0 {
        a.hw_open = true;
        a.device_ok = true;
        sys::audio_pause(false);
    }
    st.audio = Some(a);
    st.playing = true;
    Ok(())
}

fn open_path(path: &str, st: &mut State, win: &wm::Win, pixel: Option<u32>) -> Result<(), &'static str> {
    close_media(st, win);
    if !path.starts_with('/') {
        return Err("请输入绝对路径 / Enter an absolute path");
    }
    if pixel.is_none() {
        /* audio playback only needs the input bank, but visual decode needs pixels */
    }
    let input = unsafe { core::slice::from_raw_parts_mut(INPUT_VA as *mut u8, INPUT_CAP) };
    let len = read_media(path, input)? as u32;
    match player::probe_audio(&input[..len as usize]) {
        Ok(info) => {
            open_audio(info, &input[..len as usize], st)?;
        }
        Err(_) => {
            let px = pixel.ok_or("显示内存不可用")?;
            let mut frames = 0u32;
            let mut delay = 0u32;
            let mut width = 0u32;
            let mut height = 0u32;
            let mut kind = 0u32;
            let mut fmt = 0u32;
            let rc = unsafe {
                imgview_media_info(input.as_ptr(), len, &mut frames, &mut delay,
                                   &mut width, &mut height, &mut kind, &mut fmt)
            };
            if rc != 0 {
                return Err("不支持的格式（音频 WAV/MP3/FLAC/AIFF/AU；视频 AVI/MJPEG/GIF）");
            }
            let mut v = Visual {
                len,
                frames: if frames == 0 { 1 } else { frames },
                frame: 0,
                delay_ms: if delay == 0 { 100 } else { delay },
                width, height, kind, fmt,
                dims: [0, 0],
                pos_us: 0,
            };
            match render_visual(win, px, &mut v) {
                Ok(()) => {}
                Err(e) => return Err(e),
            }
            st.playing = v.frames > 1 && (kind == KIND_ANIM || kind == KIND_VIDEO);
            st.visual = Some(v);
        }
    }
    load_subtitles(path, st);
    Ok(())
}

fn load_subtitles(path: &str, st: &mut State) {
    st.subtitle = SubtitleTrack::empty();
    st.sub_len = 0;
    st.sub_loaded = false;
    let pb = path.as_bytes();
    if pb.len() < 2 || pb.len() > 250 { return; }
    let exts: [&[u8]; 4] = [b".srt", b".SRT", b".vtt", b".VTT"];
    let mut cand = [0u8; 256];
    let sub_dst = unsafe { core::slice::from_raw_parts_mut(SUB_VA as *mut u8, SUB_CAP) };
    /* Candidate construction order: append extension to the full path, then
     * replace the media extension with the subtitle extension. */
    for mode in 0..2 {
        let mut prefix_len = pb.len();
        if mode == 1 {
            /* strip the extension of the last path component */
            let mut slash = 0usize;
            let mut i = 0usize;
            while i < pb.len() {
                if pb[i] == b'/' { slash = i + 1; }
                i += 1;
            }
            let mut dot = None;
            let mut j = slash;
            while j < pb.len() {
                if pb[j] == b'.' { dot = Some(j); }
                j += 1;
            }
            prefix_len = match dot { Some(d) if d > slash => d, _ => pb.len() };
        }
        for ext in exts.iter() {
            if prefix_len + ext.len() > cand.len() { continue; }
            cand[..prefix_len].copy_from_slice(&pb[..prefix_len]);
            cand[prefix_len..prefix_len + ext.len()].copy_from_slice(ext);
            let n = prefix_len + ext.len();
            if let Ok(p) = core::str::from_utf8(&cand[..n]) {
                if let Some(sn) = read_optional(p, sub_dst) {
                    let data = sub_slice(sn);
                    let mut tr = SubtitleTrack::empty();
                    let count = tr.parse(data);
                    if count > 0 {
                        st.subtitle = tr;
                        st.sub_len = sn as u32;
                        st.sub_loaded = true;
                        st.sub_enabled = true;
                        return;
                    }
                }
            }
        }
    }
}

fn decode_cache(a: &mut AudioState) {
    let data = unsafe { core::slice::from_raw_parts(INPUT_VA as *const u8, INPUT_CAP) };
    let slice = cache_slice();
    let cap = CACHE_CAP_FRAMES;
    let prev_frames = a.cache_frames;
    a.cache_frames = 0;
    if a.backend == 0 {
        let got = player::decode_pcm_stereo(&a.info, data, a.cache_start, &mut slice[..cap * 2]);
        a.cache_frames = got;
        a.decoded_next = a.cache_start + got as u64;
        return;
    }
    let start_req = a.cache_start;
    let mut got = 0usize;
    /* Keep the final frame of the previous window as the interpolation
     * lookbehind when the decoder has already moved past it. */
    if prev_frames > 0 && start_req + 1 == a.decoded_next {
        let last = (prev_frames - 1) * 2;
        slice[0] = slice[last];
        slice[1] = slice[last + 1];
        got = 1;
    }
    let need_next = start_req + got as u64;
    if a.decoded_next != need_next {
        let mut rr = a.rate;
        let mut cc = a.channels as u32;
        let rc = if a.backend == 1 {
            unsafe { player_mp3_seek(need_next, &mut rr, &mut cc) }
        } else {
            unsafe { player_flac_seek(need_next) }
        };
        if rc == 0 {
            a.decoded_next = need_next;
        }
    }
    let mut want = cap - got;
    while want > 0 {
        let n = if a.backend == 1 {
            unsafe { player_mp3_read(slice.as_mut_ptr().add(got * 2), want as u32) }
        } else {
            unsafe { player_flac_read(slice.as_mut_ptr().add(got * 2), want as u32) }
        };
        if n <= 0 { break; }
        let n = n as usize;
        got += n;
        a.decoded_next += n as u64;
        want -= n;
    }
    a.cache_frames = got;
}

fn flush_pending(a: &mut AudioState) -> bool {
    if a.pending_frames == 0 { return true; }
    if !a.hw_open {
        a.pending_frames = 0;
        return true;
    }
    let pend = pending_slice();
    let bytes = a.pending_frames * 4;
    let got = sys::audio_write(&pend[..a.pending_frames * 2]);
    if got >= bytes as i64 {
        a.pending_frames = 0;
        return true;
    }
    if got > 0 {
        let frames = (got as usize) / 4;
        if frames == 0 { return false; }
        if let Some(rest) = a.pending_frames.checked_sub(frames) {
            pend.copy_within(frames * 2..a.pending_frames * 2, 0);
            a.pending_frames = rest;
        }
        return a.pending_frames == 0;
    }
    if got < 0 {
        a.hw_open = false;
        a.pending_frames = 0;
        return true;
    }
    false
}

fn audio_generate(a: &mut AudioState, out: &mut [i16], want_frames: usize,
                  speed: f32, volume: u8, muted: bool) -> usize {
    a.resampler.set_speed(speed);
    let mut produced = 0usize;
    let mut guard = 0u32;
    while produced < want_frames && guard < 32 {
        guard += 1;
        let idx = a.resampler.src_pos as u64;
        if idx >= a.total_frames && a.total_frames > 0 {
            a.ended = true;
            break;
        }
        let end = a.cache_start + a.cache_frames as u64;
        let need_fill = a.cache_frames < 2 || idx < a.cache_start || idx + 2 > end;
        if need_fill {
            a.cache_start = idx;
            decode_cache(a);
            if a.cache_frames < 2 {
                a.ended = true;
                break;
            }
            continue;
        }
        let remain = want_frames - produced;
        let cache = cache_slice();
        let cache_ref = &cache[..a.cache_frames * 2];
        let n = a.resampler.render(a.cache_start, cache_ref,
                                   &mut out[produced * 2..], remain,
                                   a.rate, volume, muted);
        if n == 0 {
            /* Defensive: force a refill on the next pass. */
            a.cache_start = a.resampler.src_pos as u64;
            a.cache_frames = 0;
            decode_cache(a);
            if a.cache_frames < 2 { a.ended = true; break; }
            continue;
        }
        produced += n;
    }
    produced
}

/* Returns true when the track reached its end during this pump. */
fn audio_pump(a: &mut AudioState, playing: bool, speed: f32, volume: u8,
              muted: bool, now_us: u64) -> bool {
    if !playing || a.ended {
        a.last_pump_us = now_us;
        return false;
    }
    let dt = now_us.saturating_sub(a.last_pump_us).min(100_000);
    a.last_pump_us = now_us;
    a.acc_us = (a.acc_us + dt).min(200_000);
    let due = ((a.acc_us * 48) / 1000) as usize;
    a.acc_us -= (due as u64 * 1000) / 48;
    let mut left = due;
    if a.pending_frames > 0 {
        flush_pending(a);
    }
    while left > 0 && a.pending_frames == 0 && !a.ended {
        let chunk = left.min(MAX_PENDING_FRAMES);
        let pend = pending_slice();
        let got = audio_generate(a, &mut pend[..chunk * 2], chunk, speed, volume, muted);
        if got == 0 { break; }
        a.pending_frames = got;
        left -= got;
        let flushed = flush_pending(a);
        if !flushed { break; }
        if a.ended { break; }
    }
    if a.ended && a.pending_frames == 0 {
        stop_audio_hw(a);
        return true;
    }
    false
}

fn audio_seek_to(st: &mut State, target_ms: u64) {
    let playing = st.playing;
    let now = sys::monotonic_us();
    let Some(a) = st.audio.as_mut() else { return; };
    let total_ms = if a.rate == 0 { 0 } else { a.total_frames * 1000 / a.rate as u64 };
    let ms = target_ms.min(total_ms);
    let max_frame = a.total_frames.saturating_sub(1);
    let frame = (ms.saturating_mul(a.rate as u64) / 1000).min(max_frame);
    stop_audio_hw(a);
    match a.backend {
        1 => {
            let mut r = a.rate;
            let mut c = a.channels as u32;
            let _ = unsafe { player_mp3_seek(frame, &mut r, &mut c) };
        }
        2 => { let _ = unsafe { player_flac_seek(frame) }; }
        _ => {}
    }
    a.resampler.src_pos = frame as f64;
    a.cache_start = 0;
    a.cache_frames = 0;
    a.decoded_next = frame;
    a.pending_frames = 0;
    a.acc_us = 0;
    a.ended = false;
    a.last_pump_us = now;
    if playing {
        start_audio_hw(a, now);
    }
}

fn toggle_play(st: &mut State, now_us: u64) {
    if !st.has_media() { return; }
    if st.playing {
        st.playing = false;
        if let Some(a) = st.audio.as_mut() {
            if a.hw_open {
                sys::audio_pause(true);
            }
        }
        return;
    }
    st.playing = true;
    let audio_ended = st.audio.as_ref().map_or(false, |a| a.ended);
    if audio_ended {
        audio_seek_to(st, 0);
        return;
    }
    if let Some(a) = st.audio.as_mut() {
        start_audio_hw(a, now_us);
    }
    if let Some(v) = st.visual.as_mut() {
        let total = v.frames as u64 * v.delay_ms.max(1) as u64;
        if (v.pos_us / 1000) >= total && v.kind == KIND_VIDEO {
            v.pos_us = 0;
            v.frame = 0;
        }
    }
}

fn seek_step(st: &mut State, key: u32, win: &wm::Win, pixel: Option<u32>, now_us: u64) -> bool {
    if let Some(a) = st.audio.as_ref() {
        let pos = a.resampler.position_ms(a.rate);
        let total = st.total_ms();
        let target = match key {
            wm::KEY_LEFT => pos.saturating_sub(5000),
            wm::KEY_RIGHT => (pos + 5000).min(total),
            wm::KEY_HOME => 0,
            _ => total,
        };
        audio_seek_to(st, target);
        return true;
    }
    if let Some(v) = st.visual.as_mut() {
        if v.frames <= 1 { return true; }
        if key == wm::KEY_HOME {
            v.frame = 0;
            v.pos_us = 0;
        } else if key == wm::KEY_END {
            v.frame = v.frames - 1;
            v.pos_us = v.frame as u64 * v.delay_ms as u64 * 1000;
            st.playing = false;
        } else {
            let delta: i64 = if !st.playing {
                1
            } else {
                (5000 / v.delay_ms.max(1) as u64).max(1) as i64
            };
            let mut f = v.frame as i64 + if key == wm::KEY_RIGHT { delta } else { -delta };
            if f < 0 { f = 0; }
            if f >= v.frames as i64 { f = v.frames as i64 - 1; }
            v.frame = f as u32;
            v.pos_us = v.frame as u64 * v.delay_ms as u64 * 1000;
        }
        if let Some(px) = pixel {
            let _ = render_visual(win, px, v);
        }
    }
    let _ = now_us;
    true
}

fn visual_pump(v: &mut Visual, playing: bool, speed: f32, dt_us: u64, pixel: u32,
               win: &wm::Win, error: &mut Option<&'static str>) -> bool {
    if !playing || v.frames <= 1 { return false; }
    let step = (dt_us as f64 * speed as f64) as u64;
    v.pos_us = v.pos_us.saturating_add(step);
    let frame_us = (v.delay_ms.max(1) as u64) * 1000;
    let target = v.pos_us / frame_us;
    if target >= v.frames as u64 {
        if v.kind == KIND_VIDEO {
            v.pos_us = (v.frames as u64 - 1) * frame_us;
            let last = v.frames - 1;
            if last != v.frame {
                v.frame = last;
                if let Err(e) = render_visual(win, pixel, v) {
                    *error = Some(e);
                }
                return true;
            }
            return false;
        }
        /* GIF/animation loops */
        v.pos_us %= v.frames as u64 * frame_us;
    }
    let f = ((v.pos_us / frame_us) % v.frames as u64) as u32;
    if f != v.frame {
        v.frame = f;
        if let Err(e) = render_visual(win, pixel, v) {
            *error = Some(e);
            return false;
        }
        return true;
    }
    false
}

fn build_info(st: &State) -> ([u8; 160], usize) {
    let mut l = Line::new();
    if let Some(a) = &st.audio {
        l.s(codec_name(a.info.codec));
        l.s("  ");
        l.u(a.rate as u64 / 1000);
        l.s("k ");
        if a.channels == 1 { l.s("mono"); } else { l.s("stereo"); }
        l.s("  ");
        l.time(st.position_ms());
        l.s("/");
        l.time(st.total_ms());
        l.s("  ");
        l.s(if st.playing { "PLAY" } else if a.ended { "END" } else { "PAUSE" });
        l.s("  VOL ");
        l.u(st.volume as u64);
        l.s("%  ");
        l.s(player::SPEED_LABELS[st.speed_idx]);
        if st.muted { l.s("  MUTE"); }
        if !a.device_ok { l.s("  NoAudio"); }
    } else if let Some(v) = &st.visual {
        l.s(format_name(v.fmt));
        l.s("  ");
        l.u(v.frame as u64 + 1);
        l.s("/");
        l.u(v.frames as u64);
        l.s("  ");
        l.time(st.position_ms());
        l.s("/");
        l.time(st.total_ms());
        l.s("  ");
        l.s(if st.playing { "PLAY" } else { "PAUSE" });
        l.s("  ");
        l.s(player::SPEED_LABELS[st.speed_idx]);
        l.s("  ");
        l.u(v.width as u64);
        l.s("x");
        l.u(v.height as u64);
    } else if let Some(e) = st.error {
        l.s(e);
    } else {
        l.s("输入媒体文件绝对路径并按 Enter 打开");
    }
    if st.error.is_some() && st.has_media() {
        l.s("  ! ");
        if let Some(e) = st.error { l.s(e); }
    }
    (l.buf, l.n)
}

fn button_label_speed(idx: usize) -> ([u8; 24], usize) {
    let mut b = [0u8; 24];
    let p = b"Speed ";
    let mut n = 0usize;
    for &c in p { b[n] = c; n += 1; }
    for &c in player::SPEED_LABELS[idx].as_bytes() { if n < b.len() { b[n] = c; n += 1; } }
    (b, n)
}

fn button_label_cc(st: &State) -> ([u8; 24], usize) {
    let mut b = [0u8; 24];
    let mut n = 0usize;
    let text = if !st.sub_loaded {
        "CC --"
    } else if st.sub_enabled {
        "CC On"
    } else {
        "CC Off"
    };
    for &c in text.as_bytes() { if n < b.len() { b[n] = c; n += 1; } }
    (b, n)
}

fn draw(win: &mut wm::Win, path: &[u8], st: &State, pixel: Option<u32>) {
    win.clear();
    let label = core::str::from_utf8(path).unwrap_or("");
    let mut start = label.len().saturating_sub(54);
    while !label.is_char_boundary(start) { start += 1; }
    let placeholder = ui::l("媒体路径，按 Enter 打开", "Media path, then Enter");
    win.text(8, 6, ui::text(), if path.is_empty() { placeholder } else { &label[start..] });

    let (buf, n) = build_info(st);
    let info = core::str::from_utf8(&buf[..n]).unwrap_or("");
    let info_color = if st.error.is_some() && !st.has_media() { ui::warn() } else { ui::dim() };
    win.text(8, INFO_Y, info_color, ui::fit(info, CW - 16));

    let hint = "Space play  <-/-> seek  Up/Dn vol  [/] spd  F3 mute  F4 CC  F5 reload";
    win.text(8, HINT_Y, ui::dim(), ui::fit(hint, CW - 16));

    if let Some(a) = &st.audio {
        /* Audio visual card: format + metadata + state. */
        ui::card(win, 4, MEDIA_TOP, CW - 8, MEDIA_H);
        let fmt = codec_name(a.info.codec);
        win.text_big(26, MEDIA_TOP + 96, ui::accent(), fmt);
        let mut l = Line::new();
        l.s("PCM / Stream  ");
        l.u(a.rate as u64);
        l.s(" Hz  ");
        l.s(if a.channels == 1 { "mono" } else { "stereo" });
        l.s("  16-bit output  ");
        l.time(st.total_ms());
        win.text(26, MEDIA_TOP + 132, ui::text(), ui::fit(l.str(), CW - 60));
        let mut l2 = Line::new();
        l2.s("Position ");
        l2.time(st.position_ms());
        l2.s("  /  ");
        l2.time(st.total_ms());
        win.text(26, MEDIA_TOP + 150, ui::dim(), ui::fit(l2.str(), CW - 60));
        let mut l3 = Line::new();
        l3.s(if st.playing { "Playing" } else if a.ended { "Ended" } else { "Paused" });
        l3.s("   Volume ");
        l3.u(st.volume as u64);
        l3.s("%   Speed ");
        l3.s(player::SPEED_LABELS[st.speed_idx]);
        if st.muted { l3.s("   Muted"); }
        win.text(26, MEDIA_TOP + 176, ui::text(), ui::fit(l3.str(), CW - 60));
        if a.device_ok {
            win.text(26, MEDIA_TOP + 194, ui::dim(), "Audio output: HDA 48 kHz stereo");
        } else {
            win.text(26, MEDIA_TOP + 194, ui::warn(),
                     ui::l("未检测到 HDA 音频设备，静音播放", "No HDA audio device, silent playback"));
        }
    } else if st.visual.is_some() {
        /* The decoded pixels are shown by the compositor through the surface;
         * display-list items below (subtitle overlay/progress) paint on top. */
        let _ = pixel;
    }

    /* Subtitle overlay (video area bottom or audio card bottom). */
    let t_ms = st.position_ms().min(u32::MAX as u64) as u32;
    let active_text: Option<&str> = if st.sub_enabled && st.sub_loaded && st.sub_len > 0 {
        st.subtitle.active(sub_slice(st.sub_len as usize), t_ms)
    } else {
        None
    };
    if let Some(txt) = active_text {
        let mut flat = [0u8; 128];
        let fnlen = player::flatten_subtitle(txt, &mut flat);
        if let Ok(clean) = core::str::from_utf8(&flat[..fnlen]) {
            let ty = MEDIA_TOP + MEDIA_H - 34;
            win.fill(4, ty, CW - 8, 30, ui::bg());
            win.text(16, ty + 8, ui::text(), ui::fit(clean, CW - 32));
        }
    }

    /* Progress bar. */
    let total = st.total_ms().max(1);
    let pos = st.position_ms().min(total);
    let bar_w: i64 = (CW as i64) - 16;
    let fill_w = ((pos * bar_w as u64) / total) as i16;
    win.round_fill(8, PROGRESS_Y, CW - 16, 8, 4, ui::line());
    if fill_w > 0 {
        win.round_fill(8, PROGRESS_Y, fill_w.max(4), 8, 4, ui::accent());
    }

    /* Buttons. */
    let play_label = if st.playing { ui::l("暂停", "Pause") } else { ui::l("播放", "Play") };
    ui::button(win, BTN_PLAY.0, BTN_PLAY.1, BTN_PLAY.2, BTN_PLAY.3, play_label, ui::accent());
    ui::ghost(win, BTN_VOL_DOWN.0, BTN_VOL_DOWN.1, BTN_VOL_DOWN.2, BTN_VOL_DOWN.3, "-");
    ui::ghost(win, BTN_VOL_UP.0, BTN_VOL_UP.1, BTN_VOL_UP.2, BTN_VOL_UP.3, "+");
    let (sb, sn) = button_label_speed(st.speed_idx);
    let s_speed = core::str::from_utf8(&sb[..sn]).unwrap_or("Speed");
    ui::ghost(win, BTN_SPEED.0, BTN_SPEED.1, BTN_SPEED.2, BTN_SPEED.3, s_speed);
    let (cb, cn) = button_label_cc(st);
    let s_cc = core::str::from_utf8(&cb[..cn]).unwrap_or("CC");
    if st.sub_loaded && st.sub_enabled {
        ui::button(win, BTN_CC.0, BTN_CC.1, BTN_CC.2, BTN_CC.3, s_cc, ui::accent());
    } else {
        ui::ghost(win, BTN_CC.0, BTN_CC.1, BTN_CC.2, BTN_CC.3, s_cc);
    }
    let mute_label = if st.muted { ui::l("已静音", "Muted") } else { ui::l("静音", "Mute") };
    if st.muted {
        ui::button(win, BTN_MUTE.0, BTN_MUTE.1, BTN_MUTE.2, BTN_MUTE.3, mute_label, ui::warn());
    } else {
        ui::ghost(win, BTN_MUTE.0, BTN_MUTE.1, BTN_MUTE.2, BTN_MUTE.3, mute_label);
    }

    win.invalidate();
}

fn open_from_input(path: &[u8], st: &mut State, win: &wm::Win, pixel: Option<u32>) {
    let target = core::str::from_utf8(path).unwrap_or("");
    if let Err(e) = open_path(target, st, win, pixel) {
        close_media(st, win);
        st.error = Some(e);
    } else {
        st.error = None;
    }
}

#[no_mangle]
pub extern "C" fn _start() -> ! {
    let Some(port) = ipc::lookup(wm::PORT_NAME) else { sys::exit(1) };
    if let Some(sp) = ipc::lookup(sinfo::PORT_NAME) {
        ui::init(sp);
    }
    let title = ui::l("媒体播放器", "Media Player");
    let Some(mut win) = wm::Win::create(port, 140, 90, CW as i32, CH as i32 + wm::FRAME_H, title)
        else { sys::exit(1) };

    let _h_input = buffer(INPUT_CAP + WORK_CAP, INPUT_VA);
    let pixel = buffer(PIXEL_CAP * 4, PIXEL_VA);
    let h_flac = buffer(FLAC_ARENA_CAP, FLAC_VA);
    let _h_sub = buffer(SUB_CAP, SUB_VA);
    if h_flac.is_some() {
        unsafe { player_codec_set_arena(FLAC_VA as *mut u8, FLAC_ARENA_CAP as u32); }
    }

    let mut st = State::new();
    let mut path = [0u8; 254];
    let mut len = 0usize;
    let mut slot = [0u8; 254];
    if _h_input.is_none() || _h_sub.is_none() {
        st.error = Some("媒体内存不可用");
    } else if let Some(n) = launch::take(openwith::PLAYER, &mut slot) {
        path[..n].copy_from_slice(&slot[..n]);
        len = n;
        open_from_input(&path[..len], &mut st, &win, pixel);
    }

    let mut idle = 0u32;
    let mut last_draw_us = sys::monotonic_us();
    let mut last_tick_us = last_draw_us;
    draw(&mut win, &path[..len], &st, pixel);

    loop {
        let mut dirty = false;
        let mut swap_path = false;
        while let Some(ev) = win.next_event() {
            match ev {
                wm::Ev::Close => {
                    close_audio(&mut st);
                    win.destroy();
                    sys::exit(0);
                }
                wm::Ev::Key(key, _) => {
                    dirty = true;
                    match key {
                        wm::KEY_ENTER => {
                            open_from_input(&path[..len], &mut st, &win, pixel);
                        }
                        wm::KEY_BACK => {
                            if len > 0 {
                                len -= 1;
                                while len > 0 && path[len] & 0xc0 == 0x80 { len -= 1; }
                            }
                        }
                        wm::KEY_LEFT | wm::KEY_RIGHT | wm::KEY_HOME | wm::KEY_END
                            if st.has_media() => {
                            seek_step(&mut st, key, &win, pixel, last_tick_us);
                        }
                        wm::KEY_UP if st.has_media() => {
                            st.volume = player::volume_step(st.volume, true);
                        }
                        wm::KEY_DOWN if st.has_media() => {
                            st.volume = player::volume_step(st.volume, false);
                        }
                        0x5B if st.has_media() => {
                            st.speed_idx = player::prev_speed_index(st.speed_idx);
                            if let Some(a) = st.audio.as_mut() {
                                a.resampler.set_speed(player::SPEEDS[st.speed_idx]);
                            }
                        }
                        0x5D if st.has_media() => {
                            st.speed_idx = player::next_speed_index(st.speed_idx);
                            if let Some(a) = st.audio.as_mut() {
                                a.resampler.set_speed(player::SPEEDS[st.speed_idx]);
                            }
                        }
                        0x20 | wm::KEY_F1 if st.has_media() => {
                            toggle_play(&mut st, last_tick_us);
                        }
                        wm::KEY_F2 if st.has_media() => {
                            st.speed_idx = player::next_speed_index(st.speed_idx);
                            if let Some(a) = st.audio.as_mut() {
                                a.resampler.set_speed(player::SPEEDS[st.speed_idx]);
                            }
                        }
                        wm::KEY_F3 => { st.muted = !st.muted; }
                        wm::KEY_F4 if st.has_media() => {
                            if st.sub_loaded { st.sub_enabled = !st.sub_enabled; }
                        }
                        wm::KEY_F5 if st.has_media() => {
                            /* Re-scan subtitle files beside the current path. */
                            if let Ok(p) = core::str::from_utf8(&path[..len]) {
                                load_subtitles(p, &mut st);
                            }
                        }
                        wm::KEY_F6 => { st.volume = player::volume_step(st.volume, false); }
                        wm::KEY_F7 => { st.volume = player::volume_step(st.volume, true); }
                        value => {
                            if let Some(ch) = char::from_u32(value).filter(|ch| !ch.is_control()) {
                                let mut bytes = [0u8; 4];
                                let encoded = ch.encode_utf8(&mut bytes).as_bytes();
                                if len + encoded.len() <= path.len() {
                                    path[len..len + encoded.len()].copy_from_slice(encoded);
                                    len += encoded.len();
                                }
                            }
                        }
                    }
                }
                wm::Ev::Mouse(m) if m.kind == wm::MOUSE_DOWN && m.button == wm::BUTTON_LEFT => {
                    if ui::inside(BTN_PLAY, m.x, m.y) {
                        if st.has_media() { toggle_play(&mut st, last_tick_us); }
                        dirty = true;
                    } else if ui::inside(BTN_VOL_DOWN, m.x, m.y) {
                        st.volume = player::volume_step(st.volume, false);
                        dirty = true;
                    } else if ui::inside(BTN_VOL_UP, m.x, m.y) {
                        st.volume = player::volume_step(st.volume, true);
                        dirty = true;
                    } else if ui::inside(BTN_SPEED, m.x, m.y) && st.has_media() {
                        st.speed_idx = player::next_speed_index(st.speed_idx);
                        if let Some(a) = st.audio.as_mut() {
                            a.resampler.set_speed(player::SPEEDS[st.speed_idx]);
                        }
                        dirty = true;
                    } else if ui::inside(BTN_CC, m.x, m.y) && st.has_media() {
                        if st.sub_loaded { st.sub_enabled = !st.sub_enabled; }
                        dirty = true;
                    } else if ui::inside(BTN_MUTE, m.x, m.y) {
                        st.muted = !st.muted;
                        dirty = true;
                    }
                }
                _ => {}
            }
        }

        idle += 1;
        if idle >= SLOT_POLL_TICKS {
            idle = 0;
            if let Some(n) = launch::take(openwith::PLAYER, &mut slot) {
                path[..n].copy_from_slice(&slot[..n]);
                len = n;
                swap_path = true;
                win.raise();
                open_from_input(&path[..len], &mut st, &win, pixel);
                dirty = true;
            }
        }

        let now_us = sys::monotonic_us();
        let dt_us = now_us.saturating_sub(last_tick_us).min(100_000);
        last_tick_us = now_us;
        let playing_now = st.playing;
        let speed_now = player::SPEEDS[st.speed_idx];
        let vol_now = st.volume;
        let muted_now = st.muted;

        if let Some(a) = st.audio.as_mut() {
            let finished = audio_pump(a, playing_now, speed_now, vol_now, muted_now, now_us);
            if finished {
                st.playing = false;
                dirty = true;
            }
        } else if let Some(v) = st.visual.as_mut() {
            if visual_pump(v, playing_now, speed_now, dt_us,
                           pixel.unwrap_or(0), &win, &mut st.error) {
                dirty = true;
            }
        }
        let _ = &mut swap_path;
        if st.playing && now_us.saturating_sub(last_draw_us) >= 100_000 {
            dirty = true;
        }
        if dirty {
            draw(&mut win, &path[..len], &st, pixel);
            last_draw_us = now_us;
        }
        sys::sleep_ticks(1);
    }
}
