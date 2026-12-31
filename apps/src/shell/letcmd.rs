//! The `let` builtin: evaluate arithmetic expressions as shell commands.
//!
//! Each operand is handed to [`super::arith::eval`], the same engine that
//! implements `$(( ... ))`, so assignments update shell variables and the
//! full operator set (including `++`, `--` and `?:`) is available.  The exit
//! status matches bash: 0 when the last expression is non-zero, 1 when it is
//! zero or when an expression cannot be parsed/evaluated.

use super::arith;
use super::{Cmd, Shell, Sink, Stdin};

pub(super) fn cmd_let(
    shell: &mut Shell,
    cmd: &Cmd,
    _stdin: &mut Stdin,
    out: &mut dyn Sink,
) -> i32 {
    let mut i = 1usize;
    if i < cmd.argc && cmd.argv[i] == b"--" {
        i += 1;
    }
    if i >= cmd.argc {
        out.write(b"let: expression expected\n");
        return 1;
    }
    let mut last = 0i64;
    while i < cmd.argc {
        let expr = cmd.argv[i];
        match arith::eval(shell, expr) {
            Ok(v) => last = v,
            Err(msg) => {
                out.write(b"let: ");
                out.write(expr);
                out.write(b": ");
                out.write(msg.as_bytes());
                out.write(b"\n");
                return 1;
            }
        }
        i += 1;
    }
    if last != 0 { 0 } else { 1 }
}
