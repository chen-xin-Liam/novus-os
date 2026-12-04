//! Novus OS - 图形应用最小示例（hello）。
//!
//! 一个窗口、一张卡片、一个会涨的计数器、两个按钮；关窗或 Esc 退出。
//! 这份代码是从 fileman.rs / settings.rs 里抽出来的最小骨架：只保留
//! 「查端口 → 建窗口 → 画一帧 → 收事件 → 重画」这一条主线。

#![no_std]
#![no_main]

use novus_apps::{ipc, sinfo, sys, ui, wm};

/* 客户区尺寸：不含标题栏，也不含 WM 那一像素的下边框。
 * create() 要的是「客户区 + 标题栏 + 边框」的总高度，见 FRAME_H。 */
const CW: i16 = 360;
const CH: i16 = 240;

const CARD_X: i16 = 16;
const CARD_Y: i16 = 84;
const CARD_W: i16 = CW - 32;
const CARD_H: i16 = 92;

const BTN_Y: i16 = 190;
const BTN_W: i16 = 108;
const BTN_H: i16 = 34;

/* 命中测试用的矩形，和画按钮时用的是同一组常量，所以改布局不用改两处。 */
const INC_RECT: (i16, i16, i16, i16) = (16, BTN_Y, BTN_W, BTN_H);
const QUIT_RECT: (i16, i16, i16, i16) = (CW - 16 - BTN_W, BTN_Y, BTN_W, BTN_H);

struct State {
    count: u32,
}

fn draw(win: &mut wm::Win, st: &State, accent: u32) {
    /* clear() 只是把这一帧的显示列表清空，不会把屏幕上已有内容擦掉；
     * 真正上屏发生在 invalidate() 之后 —— 也就是下面的每个绘制调用
     * 都只是往列表里追加一条命令。 */
    win.clear();

    /* 页面骨架：底色 + 大标题 + 副标题 + 分隔线，Novus 应用统一用它。 */
    ui::page(
        win,
        CW,
        CH,
        ui::l("示例应用", "Sample app"),
        ui::l("Novus 图形应用最小骨架", "The smallest GUI skeleton"),
    );

    /* 卡片：圆角面板 + 发丝边框。 */
    ui::card(win, CARD_X, CARD_Y, CARD_W, CARD_H);
    win.text(CARD_X + 14, CARD_Y + 12, ui::dim(), ui::l("点击次数", "Clicks"));

    let mut nb = [0u8; 12];
    let ns = ui::fmt_u32(st.count, &mut nb);

    win.text_big(CARD_X + 14, CARD_Y + 36, ui::text(), ns);

    /* 按钮：主按钮用强调色，次按钮用 ghost。两者都返回各自的矩形。 */
    ui::button(win, INC_RECT.0, INC_RECT.1, INC_RECT.2, INC_RECT.3,
               ui::l("点一下", "Click me"), accent);
    ui::ghost(win, QUIT_RECT.0, QUIT_RECT.1, QUIT_RECT.2, QUIT_RECT.3,
              ui::l("退出", "Quit"));

    /* 提交这一帧。shape/text 的坐标都是客户区左上角为 (0,0)。 */
    win.invalidate();
}

#[no_mangle]
pub extern "C" fn _start() -> ! {
    /* 第一行永远打到串口：任务管理器靠进程名和这行日志确认应用起来了。 */
    sys::write(b"[APP] hello up\n");

    /* 端口是用名字查找的，不写死编号。找不到就退出，码号区分失败原因。 */
    let Some(wm_port) = ipc::lookup(wm::PORT_NAME) else {
        sys::exit(1)
    };
    let Some(sys_port) = ipc::lookup(sinfo::PORT_NAME) else {
        sys::exit(2)
    };

    let title = ui::l("示例应用", "Sample app");
    let Some(mut win) = wm::Win::create(
        wm_port,
        120,
        180,
        CW as i32 + 2,
        CH as i32 + wm::FRAME_H,
        title,
    ) else {
        sys::exit(3)
    };

    /* ui 模块要 sysinfo 端口才能拿到主题色和语言；init() 之后 l() 才按
     * 系统语言返回中文或英文。 */
    ui::init(sys_port);
    let mut accent = ui::accent();

    let mut st = State { count: 0 };

    draw(&mut win, &st, accent);

    loop {
        let mut redraw = false;

        /* next_event() 把队列里已有的事件一次掏空；队列空了才画帧，
         * 这样一次重画能吸收一串移动/点击，不会每来一个事件重画一遍。 */
        while let Some(ev) = win.next_event() {
            match ev {
                wm::Ev::Close => {
                    win.destroy();
                    sys::exit(0);
                }
                wm::Ev::Mouse(m)
                    if m.kind == wm::MOUSE_DOWN && m.button == wm::BUTTON_LEFT =>
                {
                    if ui::inside(INC_RECT, m.x, m.y) {
                        st.count += 1;
                        redraw = true;
                    } else if ui::inside(QUIT_RECT, m.x, m.y) {
                        win.destroy();
                        sys::exit(0);
                    }
                }
                wm::Ev::Key(k, _) if k == wm::KEY_ESC => {
                    win.destroy();
                    sys::exit(0);
                }
                _ => {}
            }
        }

        /* 系统主题/语言变了就整体重画一遍。 */
        if ui::poll(sys_port) {
            accent = ui::accent();
            redraw = true;
        }

        if redraw {
            draw(&mut win, &st, accent);
        }

        /* B-39: block for a tick instead of spinning. yield_now() only
         * hands the CPU back for a microsecond, so this loop used to run
         * at ring3 speed and cost a whole core for an idle window. */
        sys::sleep_ticks(1);
    }
}
