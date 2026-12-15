//! Novus OS - nus-python REPL 窗口。
//!
//! 一个带运行按钮的 Python 控制台：点击 Run 执行一段预置的
//! smoke-test 脚本，结果直接写到窗口的输出区。Esc 或关窗退出。
//!
//! 这是 nus-python 的第一个真实入口 — 把 lexer → parser → compiler
//! → VM 整条链路打通，在 Novus WM 窗口里显示结果。

#![no_std]
#![no_main]

use novus_apps::{ipc, sinfo, sys, ui, wm};
use novus_apps::py::ffi;

/* 客户区尺寸 — 和 hello.rs 一样：create() 要客户区 + 标题栏 + 边框 */
const CW: i16 = 540;
const CH: i16 = 360;

const OUT_X: i16 = 16;
const OUT_Y: i16 = 64;
const OUT_W: i16 = CW - 32;
const OUT_H: i16 = CH - 64 - 52;

const RUN_Y: i16 = CH - 44;
const RUN_W: i16 = 100;
const RUN_H: i16 = 34;
const RUN_RECT: (i16, i16, i16, i16) =
    (CW - 16 - RUN_W, RUN_Y, RUN_W, RUN_H);

struct State {
    ran: bool,
    vm_ready: bool,
    output_buf: [u8; 512],
    output_len: u16,
}

fn draw(win: &mut wm::Win, st: &State, accent: u32) {
    win.clear();

    ui::page(
        win, CW, CH,
        ui::l("nus-python 控制台", "nus-python console"),
        ui::l("MicroPython-level interpreter", "MicroPython-level interpreter"),
    );

    /* 输出卡片 */
    ui::card(win, OUT_X, OUT_Y, OUT_W, OUT_H);

    if st.ran && st.output_len > 0 {
        /* 简易换行绘制 — 以 \\n 分割 */
        let mut y = OUT_Y + 14;
        let mut line_start = 0usize;
        let out = &st.output_buf[..st.output_len as usize];
        for (i, &b) in out.iter().enumerate() {
            if b == b'\n' {
                let slice_str = unsafe {
                    core::str::from_utf8_unchecked(&out[line_start..i])
                };
                win.text(OUT_X + 14, y, ui::text(), slice_str);
                y += 16;
                line_start = i + 1;
                if y > OUT_Y + OUT_H - 16 { break; }
            }
        }
        let rest = &out[line_start..];
        if !rest.is_empty() && y <= OUT_Y + OUT_H - 16 {
            let rest_str = unsafe { core::str::from_utf8_unchecked(rest) };
            win.text(OUT_X + 14, y, ui::text(), rest_str);
        }
    } else if st.vm_ready {
        win.text(OUT_X + 14, OUT_Y + 14, ui::dim(),
                 ui::l("VM 已就绪 — 点击 Run 执行 smoke 测试",
                       "VM ready — click Run to smoke-test"));
    } else {
        win.text(OUT_X + 14, OUT_Y + 14, ui::dim(),
                 ui::l("正在初始化 VM...", "Initializing VM..."));
    }

    /* Run 按钮 */
    ui::button(win, RUN_RECT.0, RUN_RECT.1, RUN_RECT.2, RUN_RECT.3,
               ui::l("Run", "Run"), accent);

    win.invalidate();
}

/// 把一段 Python 源码交给 lexer → parser → compiler → VM 执行。
fn run_smoke(buf: &mut [u8; 512], len: &mut u16) {
    /* 这是 nus-python 的第一条 Python 程序 — 打印 1 + 2 */
    let src: &[u8] = b"print(1 + 2)";

    /* 初始化 C 侧 VM（幂等 — 重复调用只会 reset） */
    unsafe { ffi::py_vm_init(); }

    /* Lexer 扫描 — 4096 token 上限；unsafe zeroed OK because run() overwrites all.
     * We use raw pointers to separate the mutable-borrow lifetime (lex) from
     * the immutable-borrow lifetime (parser) — Lexer<'a> carries a lifetime
     * that would otherwise keep tokens mutably borrowed past the scope end. */
    let mut tokens: [novus_apps::py::lexer::Token; 4096] = core::array::from_fn(|_| {
        novus_apps::py::lexer::Token {
            kind: novus_apps::py::lexer::TokenKind::Error,
            line: 0,
            start: 0,
            len: 0,
            text: b"",
        }
    });
    let n_toks: usize = {
        let lex_tokens = unsafe {
            core::slice::from_raw_parts_mut(tokens.as_mut_ptr(), 4096)
        };
        let mut lex = novus_apps::py::lexer::Lexer::new(src, lex_tokens);
        lex.run()
    };

    /* Parser — arena 分配 AST；tokens borrow is now fully released */
    let parser_tokens = unsafe {
        core::slice::from_raw_parts(tokens.as_ptr(), n_toks)
    };
    let mut arena = novus_apps::py::arena::Arena::new();
    let mut parser = novus_apps::py::parser::Parser::new(parser_tokens, &mut arena);
    let module_ast = parser.parse_module();
    if module_ast.is_null() {
        write_out(buf, len, b"[parse error]\n");
        return;
    }

    /* Compiler — 生成 PyCode（flat bytecode blob） */
    let mut compiler = novus_apps::py::compiler::Compiler::new(&mut arena);
    let code_obj = unsafe { compiler.compile_module(module_ast) };
    if code_obj.is_null() {
        write_out(buf, len, b"[compile error]\n");
        return;
    }

    /* 执行 — py_vm_exec_blob 接受整个 flat blob。
     * compiler 输出：[header][bc][consts][names][varnames][cellnames][freenames]
     * header 20 字节：bc_len(u32) + nconsts/nnames/nvarnames/nargs/vararg/kwarg/
     * ncellvars/nfreevars (u16 ×8)。后两项是闭包用到的 cell / free 名字数。
     * 以前只把裸 bc 交给 py_vm_exec，常量/名字两张表根本没进 VM。 */
    unsafe {
        let blob_ptr = code_obj as *const u8;
        let rc = ffi::py_vm_exec_blob(blob_ptr, compiler.blob_len() as u32, core::ptr::null_mut());
        if rc != 0 {
            write_out(buf, len, b"[vm exec error]\n");
            return;
        }
    }

    write_out(buf, len, b"nus-python VM ran - see COM1 for output\n");
    write_out(buf, len, b"(lexer->parser->compiler->VM chain OK)\n");
}

fn write_out(buf: &mut [u8; 512], len: &mut u16, data: &[u8]) {
    let cur = *len as usize;
    let rem = buf.len() - cur;
    let copy = if data.len() > rem { rem } else { data.len() };
    if copy > 0 {
        buf[cur..cur + copy].copy_from_slice(&data[..copy]);
        *len = (cur + copy) as u16;
    }
}

#[no_mangle]
pub extern "C" fn _start() -> ! {
    sys::write(b"[APP] nuspython up\n");

    let Some(wm_port) = ipc::lookup(wm::PORT_NAME) else { sys::exit(1) };
    let Some(sys_port) = ipc::lookup(sinfo::PORT_NAME) else { sys::exit(2) };

    let title = ui::l("nus-python", "nus-python");
    let Some(mut win) = wm::Win::create(
        wm_port, 160, 120,
        CW as i32 + 2, CH as i32 + wm::FRAME_H,
        title,
    ) else { sys::exit(3) };

    ui::init(sys_port);
    let mut accent = ui::accent();

    let mut st = State {
        ran: false,
        vm_ready: false,
        output_buf: [0u8; 512],
        output_len: 0,
    };

    /* VM init 只做一次 — lexer/parser/compiler 不依赖 C arena 初始化 */
    unsafe { ffi::py_vm_init(); }
    st.vm_ready = true;

    draw(&mut win, &st, accent);

    loop {
        let mut redraw = false;

        while let Some(ev) = win.next_event() {
            match ev {
                wm::Ev::Close => { win.destroy(); sys::exit(0); }
                wm::Ev::Mouse(m)
                    if m.kind == wm::MOUSE_DOWN && m.button == wm::BUTTON_LEFT =>
                {
                    if ui::inside(RUN_RECT, m.x, m.y) {
                        run_smoke(&mut st.output_buf, &mut st.output_len);
                        st.ran = true;
                        redraw = true;
                    }
                }
                wm::Ev::Key(k, _) if k == wm::KEY_ESC => {
                    win.destroy(); sys::exit(0);
                }
                _ => {}
            }
        }

        if ui::poll(sys_port) { accent = ui::accent(); redraw = true; }

        if redraw { draw(&mut win, &st, accent); }

        sys::sleep_ticks(1);
    }
}
