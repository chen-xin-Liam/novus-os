//! Host tests for apps/src/audio.rs (WAV header, peak/level, waveform bins
//! and MM:SS formatting) used by the built-in recorder.

#[path = "../apps/src/audio.rs"]
mod audio;

static mut CHECKS: u32 = 0;
static mut FAILURES: u32 = 0;

fn check(cond: bool, name: &str) {
    unsafe {
        CHECKS += 1;
        if !cond {
            println!("FAIL: {}", name);
            FAILURES += 1;
        }
    }
}

fn rd_u16(b: &[u8], off: usize) -> u16 {
    u16::from_le_bytes([b[off], b[off + 1]])
}

fn rd_u32(b: &[u8], off: usize) -> u32 {
    u32::from_le_bytes([b[off], b[off + 1], b[off + 2], b[off + 3]])
}

fn main() {
    check(audio::SAMPLE_RATE == 48000, "sample rate 48000");
    check(audio::BYTES_PER_SEC == 96000, "bytes per second 96000");

    let h = audio::wav_header(96000).expect("normal header");
    check(&h[0..4] == b"RIFF", "RIFF tag");
    check(rd_u32(&h, 4) == 96036, "RIFF size");
    check(&h[8..12] == b"WAVE", "WAVE tag");
    check(&h[12..16] == b"fmt ", "fmt tag");
    check(rd_u32(&h, 16) == 16, "fmt chunk size");
    check(rd_u16(&h, 20) == 1, "PCM format");
    check(rd_u16(&h, 22) == 1, "mono");
    check(rd_u32(&h, 24) == 48000, "rate");
    check(rd_u32(&h, 28) == 96000, "byte rate");
    check(rd_u16(&h, 32) == 2, "block align");
    check(rd_u16(&h, 34) == 16, "bits");
    check(&h[36..40] == b"data", "data tag");
    check(rd_u32(&h, 40) == 96000, "data size");
    let h0 = audio::wav_header(0).expect("empty header");
    check(rd_u32(&h0, 4) == 36 && rd_u32(&h0, 40) == 0, "empty sizes");
    check(audio::wav_header(u32::MAX).is_none(), "overflow rejected");
    check(audio::wav_header(u32::MAX - 35).is_none(), "boundary overflow rejected");
    check(audio::wav_header(u32::MAX - 36).is_some(), "max valid header");

    check(audio::peak_u16(&[]) == 0, "empty peak");
    check(audio::peak_u16(&[0, 0, 0, 0]) == 0, "silence peak");
    check(audio::peak_u16(&[0xFF, 0x7F]) == 32767, "max positive peak");
    check(audio::peak_u16(&[0x00, 0x80]) == 32768, "min negative peak");
    check(audio::peak_u16(&[0x01, 0x00, 0xFF]) == 1, "odd trailing byte ignored");
    check(audio::peak_u16(&[0x00, 0x00, 0x00, 0x80]) == 32768, "two sample peak");

    check(audio::level_percent(0) == 0, "level zero");
    check(audio::level_percent(32767) == 100, "level near max");
    check(audio::level_percent(32768) == 100, "level max");
    check(audio::level_percent(99999) == 100, "level clamp");
    check(audio::level_percent(16384) == 50, "level half");
    check(audio::bar_height(32767, 80) == 80, "bar max height");
    check(audio::bar_height(0, 80) == 0, "bar zero height");
    check(audio::bar_height(16384, 80) == 40, "bar half height");
    check(audio::bar_height(16384, 0) == 0, "bar zero max");

    /* 4 samples across 2 bins: positive peak 100, negative peak -400. */
    let pcm: [u8; 8] = [100, 0, 0, 0, 0, 0xFE, 0xFF, 0xFF];
    let mut bins = [0xFFu8; 2];
    check(audio::waveform_bins(&pcm, &mut bins) == 2, "two bins written");
    check(bins[0] == 1 && bins[1] == 2, "bin peaks mapped");
    let mut empty: [u8; 0] = [];
    check(audio::waveform_bins(&pcm, &mut empty) == 0, "no bins");
    let mut bins2 = [99u8; 3];
    check(audio::waveform_bins(&[], &mut bins2) == 0, "empty pcm bins");
    check(bins2 == [0, 0, 0], "empty pcm clears bins");
    let silent = [0u8; 8];
    let mut bins3 = [9u8; 4];
    audio::waveform_bins(&silent, &mut bins3);
    check(bins3 == [0, 0, 0, 0], "silent pcm bins");

    let mut tb = [0u8; 16];
    check(audio::format_time_ms(0, &mut tb) == "00:00", "time zero");
    check(audio::format_time_ms(12345, &mut tb) == "00:12", "time 12s");
    check(audio::format_time_ms(59999, &mut tb) == "00:59", "time 59s");
    check(audio::format_time_ms(60000, &mut tb) == "01:00", "time 1m");
    check(audio::format_time_ms(3599000, &mut tb) == "59:59", "time 59m59s");
    let mut tiny = [0u8; 3];
    check(audio::format_time_ms(1000, &mut tiny) == "00:", "short output buffer");

    unsafe {
        let checks = CHECKS;
        let failures = FAILURES;
        println!("audio-selftest: {} checks, {} failures", checks, failures);
        if failures != 0 {
            std::process::exit(1);
        }
    }
}
