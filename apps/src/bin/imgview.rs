#![no_std]
#![no_main]

use novus_apps::{fs, ipc, launch, openwith, sys, ui, wm};

/* A phone camera writes 2-5 MiB for a 12 MP frame (a quality-92 frame with
 * real detail lands at ~5 MB), so the smaller 512 KiB input bank rejected
 * exactly the photos the decoder learned to shrink last round: the message
 * said "between 1 byte and 512 KiB" and nothing anyone shot with a phone
 * could be opened. 8 MiB covers every 12 MP JPEG in the fixture set with
 * headroom; the bank and the 2 MiB scratch come out of one video-memory
 * object (10 MiB, under the 16 MiB per-object cap), so the pixel surface
 * moved past that span. */
const INPUT_CAP: usize = 8 * 1024 * 1024;
const WORK_CAP: usize = 2 * 1024 * 1024;
const PIXEL_CAP: usize = 512 * 320;
const INPUT_VA: u64 = 0x1000_0000; /* input + scratch: 0x1000_0000-0x10A0_0000 */
const PIXEL_VA: u64 = 0x1200_0000; /* first free page after that span */
const IMAGE_TOP: i32 = 28;
/* How often an idle window looks for a file handed to it by the file manager:
 * 25 ticks of the 1-tick sleep above, so a swap lands well under a second
 * after the double-click without stat-ing the file system every tick. */
const SLOT_POLL_TICKS: u32 = 25;

extern "C" {
    fn imgview_decode(file: *const u8, len: u32, work: *mut u8, work_size: u32,
                      pixels: *mut u32, pixel_cap: u32, dims: *mut u32) -> i32;
}

fn buffer(size: usize, va: u64) -> Option<u32> {
    let handle = sys::vmem_alloc(size as u32, 0);
    if handle == 0 || sys::vmem_map(handle, va, sys::VM_PROT_USER | sys::VM_PROT_WRITE) < 0 {
        return None;
    }
    Some(handle)
}

fn read_image(path: &str, dst: &mut [u8]) -> Result<usize, &'static str> {
    let stat = fs::stat(path).filter(|s| s.mode == fs::MODE_FILE)
        .ok_or("Cannot open image")?;
    if stat.size == 0 || stat.size > dst.len() as u64 {
        return Err("Image must be between 1 byte and 8 MiB");
    }
    let fd = fs::open(path, false).ok_or("Cannot open image")?;
    let result = (|| {
        let mut n = 0;
        let size = stat.size as usize;
        while n < size {
            let end = (n + 4096).min(size);
            let got = fs::read(fd, &mut dst[n..end]);
            if got <= 0 {
                return Err("Cannot read image");
            }
            n += got as usize;
        }
        Ok(n)
    })();
    fs::close(fd);
    result
}

fn show(win: &wm::Win, path: &str, handle: u32) -> Result<(), &'static str> {
    if !path.starts_with('/') {
        return Err("Enter an absolute image path");
    }
    let mut dims = [0; 2];
    let rc = unsafe {
        let input = core::slice::from_raw_parts_mut(INPUT_VA as *mut u8, INPUT_CAP);
        let len = read_image(path, input)?;
        imgview_decode(input.as_ptr(), len as u32, (INPUT_VA as usize + INPUT_CAP) as *mut u8,
                       WORK_CAP as u32, PIXEL_VA as *mut u32, PIXEL_CAP as u32, dims.as_mut_ptr())
    };
    if rc != 0 {
        return Err("Cannot decode image within the image limits");
    }
    if !win.surface_fit(handle, IMAGE_TOP, dims[0], dims[1]) {
        return Err("Cannot display image surface");
    }
    sys::write(b"[APP] imgview: image decoded\n");
    Ok(())
}

#[no_mangle]
pub extern "C" fn _start() -> ! {
    let Some(port) = ipc::lookup(wm::PORT_NAME) else { sys::exit(1) };
    let Some(mut win) = wm::Win::create(port, 180, 120, 512, 348 + wm::FRAME_H, "Image Viewer")
        else { sys::exit(1) };

    let handle = buffer(INPUT_CAP + WORK_CAP, INPUT_VA)
        .and_then(|_| buffer(PIXEL_CAP * 4, PIXEL_VA));
    let mut path = [0u8; 254];
    let mut len = 0;
    let mut slot = [0u8; 254];
    let mut error = if handle.is_none() { Some("Image memory unavailable") } else { None };
    let mut have_image = false;
    /* A launcher (fileman) may already have left a path for us. */
    if let Some(n) = launch::take(openwith::VIEWER, &mut slot) {
        path[..n].copy_from_slice(&slot[..n]);
        len = n;
        if let Some(handle) = handle {
            let target = core::str::from_utf8(&path[..len]).unwrap_or("");
            error = show(&win, target, handle).err();
            have_image |= error.is_none();
        }
    }
    let mut idle = 0u32;
    let mut wake_from_slot = false;
    loop {
        win.clear();
        let label = core::str::from_utf8(&path[..len]).unwrap_or("");
        let mut start = label.len().saturating_sub(48);
        while !label.is_char_boundary(start) { start += 1; }
        win.text(8, 6, ui::text(), if len == 0 { "Absolute image path, then Enter" } else { &label[start..] });
        if let Some(message) = error {
            if have_image {
                // Cover the previous image while the error is displayed.
                win.fill(0, IMAGE_TOP as i16, i16::MAX, i16::MAX, ui::bg());
            }
            win.text(8, IMAGE_TOP as i16 + 4, ui::text(), message);
        }
        win.invalidate();

        let key = loop {
            match win.next_event() {
                Some(wm::Ev::Key(key, _)) => break Some(key),
                Some(wm::Ev::Close) => { win.destroy(); sys::exit(0); }
                Some(_) => {}
                None => {
                    sys::sleep_ticks(1);
                    /* Already running and handed another file: swap it. The
                     * slot is only touched every SLOT_POLL_TICKS so a plain
                     * idle window is not stat-ing the file system per tick. */
                    idle += 1;
                    if idle >= SLOT_POLL_TICKS {
                        idle = 0;
                        if let Some(n) = launch::take(openwith::VIEWER, &mut slot) {
                            path[..n].copy_from_slice(&slot[..n]);
                            len = n;
                            wake_from_slot = true;
                            break None;
                        }
                    }
                }
            }
        };
        let Some(key) = key else {
            if wake_from_slot {
                wake_from_slot = false;
                /* The launcher that handed the path is the window under the
                 * pointer, so it was just raised by the click that chose the
                 * file. Swapping the image without raising this window left
                 * the new picture behind the file manager: the status bar said
                 * "swapping" and nothing visible changed. */
                win.raise();
                if let Some(handle) = handle {
                    let target = core::str::from_utf8(&path[..len]).unwrap_or("");
                    error = show(&win, target, handle).err();
                    have_image |= error.is_none();
                }
            }
            continue;
        };
        match key {
            wm::KEY_ENTER => {
                if let Some(handle) = handle {
                    /* Recomputed here: `label` borrowed `path` and the wait
                     * loop above may rewrite it from a launch slot. */
                    let target = core::str::from_utf8(&path[..len]).unwrap_or("");
                    error = show(&win, target, handle).err();
                    have_image |= error.is_none();
                }
            }
            wm::KEY_BACK => {
                if len > 0 {
                    len -= 1;
                    while len > 0 && path[len] & 0xc0 == 0x80 { len -= 1; }
                }
            }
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
}
