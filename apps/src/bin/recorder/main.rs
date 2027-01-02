//! Novus OS - 录音机 / Audio Recorder.
//!
//! 通过 SYS_AUDIO 从 HDA 输入流采集单声道 48 kHz / 16-bit PCM，实时绘制
//! 音量条与滚动波形，并可保存为标准 PCM WAV 文件。若本机没有可用的 HDA
//! 麦克风输入或输入流无法启动，内核会回退到确定性的模拟音源，界面与状态
//! 栏会明确标注「模拟音源」，不会把它伪装成真实麦克风。
//!
//! 快捷键：空格 开始/停止，S 保存 WAV，D 放弃，Esc 退出。

#![no_std]
#![no_main]

use core::cell::UnsafeCell;

use novus_apps::{audio, fs, ipc, sinfo, sys, ui, wm};

const CW: i16 = 640;
const CH: i16 = 500;

const WAVE_N: usize = 64;
const CHUNK: usize = 3840; /* 40 ms of mono 48 kHz / 16-bit PCM */
const MAX_SECONDS: usize = 60;
const MAX_PCM: usize = MAX_SECONDS * audio::BYTES_PER_SEC as usize;

const ST_READY: u8 = 0;
const ST_RECORDING: u8 = 1;
const ST_STOPPED: u8 = 2;
const ST_SAVED: u8 = 3;
const ST_FULL: u8 = 4;
const ST_ERROR: u8 = 5;

struct PcmWrap(UnsafeCell<[u8; MAX_PCM]>);
unsafe impl Sync for PcmWrap {}
static PCM: PcmWrap = PcmWrap(UnsafeCell::new([0u8; MAX_PCM]));

struct State {
    info: Option<sys::AudioInfo>,
    recording: bool,
    backend: u8,
    used: usize,
    wave: [u8; WAVE_N],
    level: u32,
    status: u8,
    path: [u8; 128],
    path_len: usize,
}

impl State {
    fn new() -> State {
        State {
            info: sys::audio_info(),
            recording: false,
            backend: 0,
            used: 0,
            wave: [0u8; WAVE_N],
            level: 0,
            status: ST_READY,
            path: [0u8; 128],
            path_len: 0,
        }
    }

    fn start(&mut self) {
        self.path_len = 0;
        self.used = 0;
        self.wave = [0u8; WAVE_N];
        self.level = 0;
        self.backend = 0;
        let rc = sys::audio_start(0);
        if rc != 0 {
            self.status = ST_ERROR;
            return;
        }
        let info = sys::audio_info();
        self.backend = info.map(|i| i.backend).unwrap_or(0);
        self.info = info;
        self.recording = true;
        self.status = ST_RECORDING;
    }

    fn stop(&mut self, full: bool) {
        if self.recording {
            let _ = sys::audio_stop();
            self.recording = false;
        }
        self.status = if full {
            ST_FULL
        } else if self.used > 0 {
            ST_STOPPED
        } else {
            ST_READY
        };
        self.info = sys::audio_info();
    }

    fn discard(&mut self) {
        if self.recording {
            let _ = sys::audio_stop();
            self.recording = false;
        }
        self.used = 0;
        self.wave = [0u8; WAVE_N];
        self.level = 0;
        self.path_len = 0;
        self.status = ST_READY;
        self.info = sys::audio_info();
    }

    fn save(&mut self, sys_port: u64, pcm: &[u8]) {
        if pcm.is_empty() {
            self.status = ST_READY;
            return;
        }
        let Some(hdr) = audio::wav_header(pcm.len() as u32) else {
            self.status = ST_ERROR;
            return;
        };
        let mut name = [0u8; 48];
        let nlen = build_name(&mut name, sys::localtime(), sys::getpid(),
                             sinfo::stats(sys_port).map(|s| s.uptime).unwrap_or(0));
        let _ = fs::mkdir("/Users/alice/Recordings");
        let mut out = [0u8; 128];
        if let Some(olen) = try_write("/Users/alice/Recordings", &name[..nlen],
                                      &hdr, pcm, &mut out) {
            self.path = out;
            self.path_len = olen;
            self.status = ST_SAVED;
            return;
        }
        if let Some(olen) = try_write("/tmp", &name[..nlen], &hdr, pcm, &mut out) {
            self.path = out;
            self.path_len = olen;
            self.status = ST_SAVED;
            return;
        }
        self.path_len = 0;
        self.status = ST_ERROR;
    }
}

fn push_bytes(buf: &mut [u8], n: &mut usize, s: &[u8]) {
    for &b in s {
        if *n < buf.len() {
            buf[*n] = b;
            *n += 1;
        }
    }
}

fn push_dec(buf: &mut [u8], n: &mut usize, mut v: u32) {
    let mut tmp = [0u8; 10];
    let mut tn = 0usize;
    if v == 0 {
        push_bytes(buf, n, b"0");
        return;
    }
    while v > 0 && tn < tmp.len() {
        tmp[tn] = b'0' + (v % 10) as u8;
        v /= 10;
        tn += 1;
    }
    while tn > 0 {
        tn -= 1;
        push_bytes(buf, n, &tmp[tn..tn + 1]);
    }
}

fn push_2(buf: &mut [u8], n: &mut usize, v: u32) {
    let b = [b'0' + ((v / 10) % 10) as u8, b'0' + (v % 10) as u8];
    push_bytes(buf, n, &b);
}

fn build_name(buf: &mut [u8], now: Option<sys::LocalTime>, pid: u64,
              uptime: u64) -> usize {
    let mut n = 0usize;
    if let Some(t) = now {
        push_bytes(buf, &mut n, b"rec_");
        push_2(buf, &mut n, t.year as u32 / 100);
        push_2(buf, &mut n, (t.year as u32) % 100);
        push_2(buf, &mut n, t.month as u32);
        push_2(buf, &mut n, t.day as u32);
        push_bytes(buf, &mut n, b"_");
        push_2(buf, &mut n, t.hour as u32);
        push_2(buf, &mut n, t.minute as u32);
        push_2(buf, &mut n, t.second as u32);
        push_bytes(buf, &mut n, b".wav");
    } else {
        push_bytes(buf, &mut n, b"rec_");
        push_dec(buf, &mut n, pid as u32);
        push_bytes(buf, &mut n, b"_");
        push_dec(buf, &mut n, (uptime / 100) as u32);
        push_bytes(buf, &mut n, b".wav");
    }
    n
}

fn try_write(dir: &str, name: &[u8], hdr: &[u8; 44], pcm: &[u8],
             out: &mut [u8; 128]) -> Option<usize> {
    let mut path = [0u8; 128];
    let mut n = 0usize;
    push_bytes(&mut path, &mut n, dir.as_bytes());
    push_bytes(&mut path, &mut n, b"/");
    push_bytes(&mut path, &mut n, name);
    let s = core::str::from_utf8(&path[..n]).ok()?;
    let Ok(fd) = fs::openat(fs::AT_FDCWD, s,
                            fs::O_WRONLY | fs::O_CREAT | fs::O_TRUNC) else {
        return None;
    };
    let ok = fs::write_all(fd, hdr) && fs::write_all(fd, pcm);
    fs::close(fd);
    if !ok {
        return None;
    }
    out[..n].copy_from_slice(&path[..n]);
    Some(n)
}

fn btn_rects(cx: i16) -> [(i16, i16, i16, i16); 3] {
    let y = 342i16;
    let x1 = cx + 12;
    let x2 = x1 + 126 + 8;
    let x3 = x2 + 116 + 8;
    [(x1, y, 126, 30), (x2, y, 116, 30), (x3, y, 104, 30)]
}

fn draw(win: &mut wm::Win, st: &State, accent: u32) {
    win.clear();
    ui::page(win, ui::cw(), ui::ch(), ui::l("录音机", "Audio Recorder"),
             ui::l("麦克风录音 · WAV · 实时波形", "Microphone capture · WAV · live waveform"));
    let cx = ui::content_x();
    let cw = ui::content_w();

    /* 状态卡 */
    ui::card(win, cx, 64, cw, 92);
    let status = match st.status {
        ST_RECORDING => ui::l("录音中", "Recording"),
        ST_STOPPED => ui::l("已停止，可保存 WAV", "Stopped - ready to save"),
        ST_SAVED => ui::l("已保存 WAV", "WAV saved"),
        ST_FULL => ui::l("已达到 60 秒上限", "60 s limit reached"),
        ST_ERROR => ui::l("音频服务或保存失败", "Audio service or save failed"),
        _ => ui::l("就绪", "Ready"),
    };
    let color = if st.recording {
        ui::danger()
    } else if st.status == ST_ERROR {
        ui::danger()
    } else if st.status == ST_SAVED {
        ui::good()
    } else {
        ui::text()
    };
    win.text(cx + 12, 74, ui::dim(), ui::l("状态", "Status"));
    win.text(cx + 64, 74, color, status);

    let mut tb = [0u8; 16];
    let ms = (st.used as u64 * 1000) / audio::BYTES_PER_SEC as u64;
    let ts = audio::format_time_ms(ms, &mut tb);
    win.text(cx + 12, 98, ui::dim(), ui::l("时长", "Duration"));
    win.text_big(cx + 64, 94, ui::text(), ts);

    let src = match (st.backend, st.info.as_ref().map(|i| i.ready).unwrap_or(0)) {
        (sys::AUDIO_BACKEND_HDA, _) => ui::l("输入：HDA 麦克风输入流",
                                             "Input: HDA microphone stream"),
        (sys::AUDIO_BACKEND_SIM, _) => ui::l("输入：模拟音源（未检测到可用麦克风）",
                                             "Input: simulated source (no usable mic)"),
        (_, r) if r != 0 => ui::l("输入：HDA 输入可用（点击开始录音）",
                                  "Input: HDA capture available"),
        _ => ui::l("输入：未检测到 HDA 输入，开始后使用模拟音源",
                   "Input: no HDA capture, simulated source will be used"),
    };
    win.text(cx + 12, 128, ui::dim(), src);

    /* 波形与音量卡 */
    ui::card(win, cx, 162, cw, 154);
    win.text(cx + 12, 172, ui::dim(), ui::l("实时波形", "Live waveform"));
    let x0 = cx + 12;
    let y0 = 194i16;
    let wave_h = 84i16;
    let cy = y0 + wave_h / 2;
    win.shape(wm::OP_HLINE, x0, cy, cw - 24, 1, ui::line());
    for i in 0..WAVE_N {
        let v = st.wave[i];
        if v == 0 {
            continue;
        }
        let h = ((v as i32 * wave_h as i32) / 100) as i16;
        let h = if h < 2 { 2 } else { h };
        let bx = x0 + (i as i16) * 7;
        win.fill(bx, cy - h / 2, 4, h, accent);
    }
    let mut lb = [0u8; 8];
    let ls = ui::fmt_u32(st.level.min(100), &mut lb);
    win.text(cx + 12, 286, ui::dim(), ui::l("音量", "Level"));
    win.text(cx + 54, 286, ui::text(), ls);
    win.text(cx + 54 + ui::width(ls) + 2, 286, ui::dim(), "%");
    ui::progress(win, cx + 96, 292, cw - 108, (st.level.min(100) * 10) as u16);

    /* 控制卡 */
    ui::card(win, cx, 324, cw, 82);
    let r = btn_rects(cx);
    let start_label = if st.recording {
        ui::l("停止录音", "Stop")
    } else if st.used > 0 {
        ui::l("重新录音", "Record again")
    } else {
        ui::l("开始录音", "Start")
    };
    if st.recording {
        ui::button(win, r[0].0, r[0].1, r[0].2, r[0].3, start_label, ui::danger());
    } else {
        ui::button(win, r[0].0, r[0].1, r[0].2, r[0].3, start_label, accent);
    }
    let can_save = st.used > 0 && !st.recording;
    let save_label = ui::l("保存 WAV", "Save WAV");
    if can_save {
        ui::button(win, r[1].0, r[1].1, r[1].2, r[1].3, save_label, ui::good());
    } else {
        ui::ghost(win, r[1].0, r[1].1, r[1].2, r[1].3, save_label);
    }
    ui::ghost(win, r[2].0, r[2].1, r[2].2, r[2].3, ui::l("放弃", "Discard"));

    /* 保存路径与格式说明 */
    win.text(cx, 416, ui::dim(),
             ui::l("WAV · PCM 48 kHz · 16-bit · 单声道 · 最长 60 秒",
                   "WAV PCM 48 kHz 16-bit mono, max 60 s"));
    if st.path_len > 0 {
        let p = core::str::from_utf8(&st.path[..st.path_len]).unwrap_or("");
        win.text(cx, 438, ui::good(), ui::fit(p, ui::cw() - 4));
    } else if st.backend == sys::AUDIO_BACKEND_SIM && st.recording {
        win.text(cx, 438, ui::warn(),
                 ui::l("当前为模拟音源，不是真实麦克风录音",
                       "Simulated source active - not a real microphone"));
    }
    win.text(cx, ui::ch() - 26, ui::dim(),
             ui::l("空格 开始/停止 · S 保存 · D 放弃 · Esc 退出",
                   "Space start/stop · S save · D discard · Esc quit"));
    win.invalidate();
}

#[no_mangle]
pub extern "C" fn _start() -> ! {
    sys::write(b"[APP] recorder up\n");
    let Some(wm_port) = ipc::lookup(wm::PORT_NAME) else { sys::exit(1) };
    let Some(sys_port) = ipc::lookup(sinfo::PORT_NAME) else { sys::exit(2) };

    let (wx, wy, cw, ch) = ui::window_size(sys_port, CW, CH);
    let Some(mut win) = wm::Win::create(
        wm_port, wx as i32, wy as i32, cw as i32 + 2, ch as i32 + wm::FRAME_H,
        ui::l("录音机", "Audio Recorder"),
    ) else {
        sys::exit(3)
    };
    ui::set_layout(cw, ch, CW, CH);
    ui::init(sys_port);
    let mut accent = ui::accent();

    let pcm = unsafe { &mut *PCM.0.get() };
    let mut st = State::new();
    draw(&mut win, &st, accent);
    let mut redraw_tick = 0u32;

    loop {
        let mut redraw = false;

        while let Some(ev) = win.next_event() {
            match ev {
                wm::Ev::Close => {
                    if st.recording {
                        let _ = sys::audio_stop();
                    }
                    win.destroy();
                    sys::exit(0);
                }
                wm::Ev::Key(k, _) => {
                    if k == wm::KEY_ESC {
                        if st.recording {
                            let _ = sys::audio_stop();
                        }
                        win.destroy();
                        sys::exit(0);
                    } else if k == b' ' as u32 {
                        if st.recording {
                            st.stop(false);
                        } else {
                            st.start();
                        }
                        redraw = true;
                    } else if k == b'S' as u32 || k == b's' as u32 {
                        if st.used > 0 && !st.recording {
                            let used = st.used;
                            st.save(sys_port, &pcm[..used]);
                            redraw = true;
                        }
                    } else if k == b'D' as u32 || k == b'd' as u32 {
                        st.discard();
                        redraw = true;
                    }
                }
                wm::Ev::Mouse(m) => {
                    if m.kind == wm::MOUSE_DOWN && (m.button & wm::BUTTON_LEFT) != 0 {
                        let r = btn_rects(ui::content_x());
                        if ui::inside(r[0], m.x, m.y) {
                            if st.recording {
                                st.stop(false);
                            } else {
                                st.start();
                            }
                            redraw = true;
                        } else if ui::inside(r[1], m.x, m.y) {
                            if st.used > 0 && !st.recording {
                                let used = st.used;
                                st.save(sys_port, &pcm[..used]);
                                redraw = true;
                            }
                        } else if ui::inside(r[2], m.x, m.y) {
                            st.discard();
                            redraw = true;
                        }
                    }
                }
                _ => {}
            }
        }

        if st.recording {
            if st.used + CHUNK <= MAX_PCM {
                let start = st.used;
                let end = (start + CHUNK).min(MAX_PCM);
                let n = sys::audio_read(&mut pcm[start..end]);
                if n > 0 {
                    let nb = n as usize;
                    let peak = audio::peak_u16(&pcm[start..start + nb]);
                    st.used = start + nb;
                    st.level = audio::level_percent(peak) as u32;
                    st.wave.copy_within(1.., 0);
                    st.wave[WAVE_N - 1] = st.level as u8;
                    if st.used >= MAX_PCM {
                        st.stop(true);
                        redraw = true;
                    } else {
                        redraw_tick += 1;
                        if redraw_tick >= 3 {
                            redraw_tick = 0;
                            redraw = true;
                        }
                    }
                }
            } else {
                st.stop(true);
                redraw = true;
            }
        }

        if ui::poll(sys_port) {
            accent = ui::accent();
            redraw = true;
        }
        if redraw {
            draw(&mut win, &st, accent);
        }
        sys::sleep_ticks(1);
    }
}
