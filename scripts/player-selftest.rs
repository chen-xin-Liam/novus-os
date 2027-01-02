//! Host-side regression test for the native media player core
//! (`apps/src/player.rs`): container probing, PCM decode, subtitles, speed and
//! volume mixing. The ring-3 player app links the exact same file.
//!
//! Run through scripts/player-selftest.sh (or compile with host rustc).

#[path = "../apps/src/player.rs"]
mod player;

use player::*;

fn put_le16(v: &mut Vec<u8>, x: u16) { v.extend_from_slice(&x.to_le_bytes()); }
fn put_le32(v: &mut Vec<u8>, x: u32) { v.extend_from_slice(&x.to_le_bytes()); }
fn put_be16(v: &mut Vec<u8>, x: u16) { v.extend_from_slice(&x.to_be_bytes()); }
fn put_be32(v: &mut Vec<u8>, x: u32) { v.extend_from_slice(&x.to_be_bytes()); }

fn wav_pcm(rate: u32, ch: u16, bits: u16, pcm: &[u8]) -> Vec<u8> {
    let mut v = Vec::new();
    let align = ch * (bits / 8);
    let bytes_per_sec = rate * align as u32;
    v.extend_from_slice(b"RIFF");
    put_le32(&mut v, 0);
    v.extend_from_slice(b"WAVE");
    v.extend_from_slice(b"fmt ");
    put_le32(&mut v, 16);
    put_le16(&mut v, 1);
    put_le16(&mut v, ch);
    put_le32(&mut v, rate);
    put_le32(&mut v, bytes_per_sec);
    put_le16(&mut v, align);
    put_le16(&mut v, bits);
    v.extend_from_slice(b"data");
    put_le32(&mut v, pcm.len() as u32);
    v.extend_from_slice(pcm);
    let riff_len = (v.len() - 8) as u32;
    v[4..8].copy_from_slice(&riff_len.to_le_bytes());
    v
}

fn run_selftest(codec_fixture_dir: Option<&str>) {
    let mut checks = 0u32;
    let mut bad = 0u32;
    macro_rules! check {
        ($cond:expr, $name:expr) => {{
            checks += 1;
            if !$cond {
                bad += 1;
                println!("FAIL {}", $name);
            }
        }};
    }

    // ---- format_time ------------------------------------------------------
    let mut tb = [0u8; 16];
    let n = format_time(0, &mut tb);
    check!(core::str::from_utf8(&tb[..n]) == Ok("00:00"), "format_time 0");
    let n = format_time(61_000, &mut tb);
    check!(core::str::from_utf8(&tb[..n]) == Ok("01:01"), "format_time 61s");
    let n = format_time(3_661_000, &mut tb);
    check!(core::str::from_utf8(&tb[..n]) == Ok("1:01:01"), "format_time 1h");

    // ---- speed/volume helpers --------------------------------------------
    check!(next_speed_index(DEFAULT_SPEED) == 3, "next speed from default");
    check!(prev_speed_index(DEFAULT_SPEED) == 1, "prev speed from default");
    check!(next_speed_index(SPEEDS.len() - 1) == 0, "speed wraps forward");
    check!(prev_speed_index(0) == SPEEDS.len() - 1, "speed wraps backward");
    check!(SPEEDS[DEFAULT_SPEED] == 1.0, "default speed is 1.0");
    check!(volume_step(100, true) == 100, "volume ceiling");
    check!(volume_step(0, false) == 0, "volume floor");
    check!(volume_step(48, true) == 53, "volume +5");
    check!(volume_step(48, false) == 43, "volume -5");
    check!(volume_step(3, false) == 0, "volume step down to zero");

    // ---- subtitles: SRT with BOM + CRLF + multiline -----------------------
    let srt: &[u8] = b"\xEF\xBB\xBF1\r\n00:00:01,000 --> 00:00:03,500\r\nHello <world>\r\nsecond line\r\n\r\n2\r\n00:00:05,250 --> 00:00:06,000\r\n\xE4\xB8\xAD\xE6\x96\x87\xE5\xAD\x97\xE5\xB9\x95\r\n\r\n3\r\nbroken timing line\r\nignored\r\n\r\n";
    let mut track = SubtitleTrack::empty();
    let cues = track.parse(srt);
    check!(cues == 2, "srt cue count");
    check!(track.active(srt, 500).is_none(), "srt before first cue");
    let a = track.active(srt, 1000).unwrap_or("");
    check!(a.starts_with("Hello <world>") && a.ends_with("second line"), "srt multiline cue text");
    check!(track.active(srt, 3500).is_none(), "srt cue end is exclusive");
    check!(track.active(srt, 5500) == Some("中文字幕"), "srt utf8 text");
    check!(track.active(srt, 6000).is_none(), "srt last cue ended");

    // ---- subtitles: WebVTT with dot fractions and hour field -------------
    let vtt: &[u8] = b"WEBVTT\n\nNOTE comment\n\n00:00:00.500 --> 00:00:01.250\nVTT line 1\n\n01:02:03.004 --> 01:02:04.000\nlate\n";
    let mut vt = SubtitleTrack::empty();
    check!(vt.parse(vtt) == 2, "vtt cue count");
    check!(vt.active(vtt, 500) == Some("VTT line 1"), "vtt middle dot");
    check!(vt.active(vtt, 1_000).is_some(), "vtt active before end");
    check!(vt.active(vtt, 3_723_004) == Some("late"), "vtt hour/min/sec parse");

    // ---- subtitle flattening ---------------------------------------------
    let mut flat = [0u8; 64];
    let n = flatten_subtitle("line one\r\n  line two\t!", &mut flat);
    check!(core::str::from_utf8(&flat[..n]) == Ok("line one line two !"), "flatten subtitle");

    // ---- WAV PCM16 stereo ------------------------------------------------
    let mut raw = Vec::new();
    for i in 0..8i16 {
        put_le16(&mut raw, ((i as i16) * 1000) as u16);
        put_le16(&mut raw, (-(i as i16) * 500) as u16);
    }
    let wav = wav_pcm(48000, 2, 16, &raw);
    let wi = probe_audio(&wav).expect("probe wav s16");
    check!(wi.codec == AudioCodec::Wav && wi.rate == 48000 && wi.channels == 2 && wi.bits == 16, "wav s16 metadata");
    check!(wi.total_frames == 8, "wav s16 frame count");
    let mut out = [0i16; 32];
    let got = decode_pcm_stereo(&wi, &wav, 0, &mut out);
    check!(got == 8, "wav decode count");
    check!(out[0] == 0 && out[1] == 0 && out[6] == 3000 && out[7] == -1500, "wav decode samples");
    let got2 = decode_pcm_stereo(&wi, &wav, 5, &mut out);
    check!(got2 == 3 && out[0] == 5000 && out[1] == -2500, "wav decode mid seek");
    let got3 = decode_pcm_stereo(&wi, &wav, 99, &mut out);
    check!(got3 == 0, "wav decode past end");

    // ---- WAV 8-bit mono --------------------------------------------------
    let wav8 = wav_pcm(8000, 1, 8, &[0, 128, 255]);
    let i8 = probe_audio(&wav8).expect("probe wav u8");
    let mut o8 = [0i16; 6];
    check!(decode_pcm_stereo(&i8, &wav8, 0, &mut o8) == 3, "wav u8 count");
    check!(o8[0] == -32768 && o8[1] == -32768 && o8[2] == 0 && o8[4] == 32512 && o8[5] == 32512, "wav u8 mono duplicate");

    // ---- WAV 24-bit stereo ----------------------------------------------
    let mut raw24 = Vec::new();
    raw24.extend_from_slice(&[0x00, 0x00, 0x80]); // -8388608 -> -32768
    raw24.extend_from_slice(&[0xFF, 0xFF, 0x7F]); // 8388607 -> 32767
    let wav24 = wav_pcm(44100, 2, 24, &raw24);
    let i24 = probe_audio(&wav24).expect("probe wav s24");
    let mut o24 = [0i16; 2];
    check!(decode_pcm_stereo(&i24, &wav24, 0, &mut o24) == 1, "wav s24 count");
    check!(o24[0] == -32768 && o24[1] == 32767, "wav s24 sign");

    // ---- WAV float32 -----------------------------------------------------
    let mut rawf = Vec::new();
    rawf.extend_from_slice(&0.5f32.to_le_bytes());
    rawf.extend_from_slice(&(-0.25f32).to_le_bytes());
    let mut wavf = wav_pcm(48000, 2, 32, &rawf);
    let fmt_pos = 20usize;
    wavf[fmt_pos..fmt_pos + 2].copy_from_slice(&3u16.to_le_bytes());
    let inf = probe_audio(&wavf).expect("probe wav float");
    let mut of = [0i16; 2];
    check!(decode_pcm_stereo(&inf, &wavf, 0, &mut of) == 1, "wav float count");
    check!(of[0] == 16384 && of[1] == -8192, "wav float scale");
    check!(inf.is_float, "wav float flag");

    // ---- WAVE_FORMAT_EXTENSIBLE (PCM subformat) --------------------------
    let mut wext = Vec::new();
    wext.extend_from_slice(b"RIFF");
    put_le32(&mut wext, 0);
    wext.extend_from_slice(b"WAVE");
    wext.extend_from_slice(b"fmt ");
    put_le32(&mut wext, 40);
    put_le16(&mut wext, 0xFFFE);
    put_le16(&mut wext, 2);
    put_le32(&mut wext, 48000);
    put_le32(&mut wext, 192000);
    put_le16(&mut wext, 4);
    put_le16(&mut wext, 16);
    put_le16(&mut wext, 22);
    put_le16(&mut wext, 16);
    put_le32(&mut wext, 3);
    // PCM subformat GUID: 00000001-0000-0010-8000-00aa00389b71
    wext.extend_from_slice(&[1, 0, 0, 0, 0, 0, 0x10, 0, 0x80, 0, 0, 0xaa, 0, 0x38, 0x9b, 0x71]);
    wext.extend_from_slice(b"data");
    put_le32(&mut wext, 4);
    put_le16(&mut wext, 1234);
    put_le16(&mut wext, -4321i16 as u16);
    let riff_len = (wext.len() - 8) as u32;
    wext[4..8].copy_from_slice(&riff_len.to_le_bytes());
    let ie = probe_audio(&wext).expect("probe wav extensible");
    check!(ie.codec == AudioCodec::Wav && ie.rate == 48000 && ie.total_frames == 1, "wav extensible metadata");
    let mut oe = [0i16; 2];
    check!(decode_pcm_stereo(&ie, &wext, 0, &mut oe) == 1 && oe[0] == 1234 && oe[1] == -4321, "wav extensible decode");

    // ---- AIFF PCM16 big-endian -------------------------------------------
    let mut aiff = Vec::new();
    aiff.extend_from_slice(b"FORM");
    put_be32(&mut aiff, 0);
    aiff.extend_from_slice(b"AIFF");
    aiff.extend_from_slice(b"COMM");
    put_be32(&mut aiff, 18);
    put_be16(&mut aiff, 2);
    put_be32(&mut aiff, 2);
    put_be16(&mut aiff, 16);
    // 80-bit extended 48000: exponent 0x400E, mantissa 48000 << 48
    put_be16(&mut aiff, 0x400E);
    let mant: u64 = 48000u64 << 48;
    aiff.extend_from_slice(&mant.to_be_bytes());
    aiff.extend_from_slice(b"SSND");
    put_be32(&mut aiff, 8 + 4);
    put_be32(&mut aiff, 0);
    put_be32(&mut aiff, 0);
    put_be16(&mut aiff, 0x1234);
    put_be16(&mut aiff, -0x1234i16 as u16);
    let form_len = (aiff.len() - 8) as u32;
    aiff[4..8].copy_from_slice(&form_len.to_be_bytes());
    let ia = probe_audio(&aiff).expect("probe aiff");
    check!(ia.codec == AudioCodec::Aiff && ia.rate == 48000 && ia.channels == 2 && ia.total_frames == 1, "aiff metadata");
    let mut oa = [0i16; 2];
    check!(decode_pcm_stereo(&ia, &aiff, 0, &mut oa) == 1 && oa[0] == 0x1234 && oa[1] == -0x1234, "aiff decode big endian");

    // ---- AU PCM16 big-endian mono ----------------------------------------
    let mut au = Vec::new();
    au.extend_from_slice(b".snd");
    put_be32(&mut au, 24);
    put_be32(&mut au, 4);
    put_be32(&mut au, 3); // 16-bit linear PCM
    put_be32(&mut au, 8000);
    put_be32(&mut au, 1);
    put_be16(&mut au, 1000);
    put_be16(&mut au, -1000i16 as u16);
    let iu = probe_audio(&au).expect("probe au");
    check!(iu.codec == AudioCodec::Au && iu.rate == 8000 && iu.channels == 1 && iu.total_frames == 2, "au metadata");
    let mut ou = [0i16; 4];
    check!(decode_pcm_stereo(&iu, &au, 0, &mut ou) == 2 && ou[0] == 1000 && ou[1] == 1000 && ou[2] == -1000 && ou[3] == -1000, "au decode mono");

    // ---- FLAC STREAMINFO probing -----------------------------------------
    let mut flac = Vec::new();
    flac.extend_from_slice(b"fLaC");
    flac.push(0x80); // last metadata block, type 0 (STREAMINFO)
    flac.extend_from_slice(&[0, 0, 34]);
    let mut si = [0u8; 34];
    si[0..2].copy_from_slice(&16u16.to_be_bytes());
    si[2..4].copy_from_slice(&16u16.to_be_bytes());
    let mut v = 0u64;
    v |= 16u64;              // total samples 36 bits
    v |= (15u64) << 36;      // bits-1 = 15 (16-bit)
    v |= (1u64) << 41;       // channels-1 = 1 (stereo)
    v |= (48000u64) << 44;   // sample rate 20 bits
    si[10..18].copy_from_slice(&v.to_be_bytes());
    flac.extend_from_slice(&si);
    flac.extend_from_slice(&[0xFF, 0xF8]); // placeholder frame bytes
    let ifl = probe_audio(&flac).expect("probe flac");
    check!(ifl.codec == AudioCodec::Flac && ifl.rate == 48000 && ifl.channels == 2 && ifl.bits == 16 && ifl.total_frames == 16, "flac streaminfo");
    check!(ifl.data_off == flac.len() as u32 - 2, "flac frame offset");

    // ---- MP3 header probing (ID3 + MPEG1 Layer III 128k 44.1k stereo) ----
    let mut mp3 = Vec::new();
    mp3.extend_from_slice(b"TAG");
    mp3.extend_from_slice(&[0u8; 7]);
    mp3.extend_from_slice(&[0xFF, 0xFB, 0x90, 0x00]);
    mp3.extend_from_slice(&[0u8; 413]);
    let im = probe_audio(&mp3).expect("probe mp3");
    check!(im.codec == AudioCodec::Mp3 && im.rate == 44100 && im.channels == 2 && im.total_frames > 0, "mp3 header probe");
    // ID3v2 skip: 10-byte header + 10 bytes payload, then frame sync.
    let mut mp3id3 = Vec::new();
    mp3id3.extend_from_slice(b"ID3\x03\x00\x00\x00\x00\x00\x0A");
    mp3id3.extend_from_slice(&[0u8; 10]);
    mp3id3.extend_from_slice(&[0xFF, 0xFB, 0x90, 0x00]);
    mp3id3.extend_from_slice(&[0u8; 100]);
    let im2 = probe_audio(&mp3id3).expect("probe id3 mp3");
    check!(im2.codec == AudioCodec::Mp3 && im2.data_off == 20, "mp3 id3v2 skip");
    check!(probe_audio(b"definitely not media").is_err(), "reject unknown format");
    check!(probe_audio(b"RIFF\x00\x00\x00\x00WAVEjunk").is_err(), "reject empty wav");

    // ---- resampler: exact copy, volume, mute -----------------------------
    let mut cache = [0i16; 2000]; // 1000 stereo frames: L=i*10, R=-i*10
    for i in 0..1000i16 {
        cache[i as usize * 2] = i * 10;
        cache[i as usize * 2 + 1] = -i * 10;
    }
    let mut r = Resampler::new();
    let mut out = [0i16; 16];
    let n = r.render(0, &cache, &mut out, 8, 48000, 100, false);
    check!(n == 8, "resample 1x count");
    check!(out[0] == 0 && out[2] == 10 && out[4] == 20 && out[8] == 40 && out[9] == -40, "resample 1x exact");
    check!(r.position_ms(48000) == 0, "position 0ms");
    r.src_pos = 48000.0;
    check!(r.position_ms(48000) == 1000, "position 1000ms");
    r.set_speed(2.0);
    r.src_pos = 0.0;
    let n = r.render(0, &cache, &mut out, 4, 48000, 100, false);
    check!(n == 4 && out[0] == 0 && out[2] == 20 && out[4] == 40 && out[6] == 60, "resample 2x step");
    r.set_speed(0.5);
    r.src_pos = 0.0;
    let n = r.render(0, &cache, &mut out, 4, 48000, 100, false);
    check!(n == 4 && out[0] == 0 && out[2] == 5 && out[4] == 10 && out[6] == 15, "resample 0.5x interpolate");
    r.set_speed(1.0);
    r.src_pos = 0.0;
    let n = r.render(0, &cache, &mut out, 4, 48000, 50, false);
    check!(n == 4 && out[2] == 5 && out[3] == -5, "resample 50% volume");
    r.src_pos = 0.0;
    let n = r.render(0, &cache, &mut out, 4, 48000, 100, true);
    check!(n == 4 && out[..8].iter().all(|&x| x == 0), "resample mute");
    // 44.1 kHz -> 48 kHz: 480 output frames consume 441 source frames.
    r.set_speed(1.0);
    r.src_pos = 0.0;
    let mut out2 = [0i16; 960];
    let n = r.render(0, &cache, &mut out2, 480, 44100, 100, false);
    check!(n == 480, "resample 44.1k count");
    check!(out2[2] == 9 && (out2[4] == 18 || out2[4] == 19), "resample 44.1k interpolated");
    check!((r.src_pos - 441.0).abs() < 0.01, "resample 44.1k position");
    // Cache boundary stops early rather than reading past the cache.
    r.set_speed(1.0);
    r.src_pos = 998.0;
    let n = r.render(0, &cache, &mut out, 8, 48000, 100, false);
    check!(n == 1, "resample stops at last interpolable frame");
    r.seek_ms(1000, 48000);
    check!(r.src_pos == 48000.0, "seek_ms");

    // ---- optional compressed-codec fixtures (if present next to script) --
    if let Some(dir) = codec_fixture_dir {
        // The C codec self-test covers decode output; here only the Rust
        // probe has to accept a real-looking MP3/FLAC header from fixture.
        let _ = dir;
    }

    println!("player-selftest: {} checks, {} failed", checks, bad);
    if bad != 0 {
        std::process::exit(1);
    }
    let _ = &mut checks;
}

fn main() {
    let args: Vec<String> = std::env::args().collect();
    let dir = args.get(1).map(|s| s.as_str());
    run_selftest(dir);
}
