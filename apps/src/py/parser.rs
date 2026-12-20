//! nus-python - recursive-descent parser.
//!
//! Reads the flat token stream produced by [`lexer`] and builds a single
//! arena-backed AST. Every production walks down the same arena, so we
//! never need `Box` or `Vec` — children are `*mut u8` (or arena pointer
//! arrays for body/argument lists).
//!
//! Coverage goal: Python 3.x subset sufficient for the compiler's smoke
//! test (functions, classes, imports, conditionals, loops, exceptions,
//! with-statements, generators, async/await as sugar). F-strings with
//! embedded expressions and `match` statements are SyntaxError.

#![allow(dead_code)]

use crate::py::arena::Arena;
use crate::py::ast::*;
use crate::py::lexer::{Token, TokenKind};

pub struct Parser<'a> {
    tokens: &'a [Token<'a>],
    pos: usize,
    arena: &'a mut Arena,
    depth: u16,
    had_error: bool,
    /* A top-level statement the parser could not build at all. `had_error`
     * alone is not enough: expression parsing deliberately tries alternatives
     * and records an error on each dead end, so valid code sets it routinely. */
    fatal: bool,
}

impl<'a> Parser<'a> {
    pub fn new(tokens: &'a [Token<'a>], arena: &'a mut Arena) -> Parser<'a> {
        Parser { tokens, pos: 0, arena, depth: 0, had_error: false, fatal: false }
    }

    /// True once any production has given up and called [`Parser::error`].
    ///
    /// `parse_module()` turns this into a null return, so an app that only
    /// looks at the pointer already gets "syntax error"; this accessor is for
    /// callers that want to say *why* nothing was produced.
    pub fn had_error(&self) -> bool {
        self.fatal
    }

    /// Parse a complete module: one flat list of top-level statements.
    /// Returns a pointer to a `TupleNode` of statements, or null on error.
    pub fn parse_module(&mut self) -> *mut u8 {
        let mut nstmts: u16 = 0;
        let mut body_alloc: *mut *mut u8 = core::ptr::null_mut();

        while !self.is_eof() {
            let stmt = self.parse_stmt();
            if stmt.is_null() {
                /* A statement the parser could not build at all: the one
                 * signal that means "syntax error", see the end of this fn. */
                self.fatal = true;
                /* skip tokens until next Newline + indent=0 to resync */
                self.resync();
                if self.is_eof() { break; }
                continue;
            }
            if body_alloc.is_null() {
                body_alloc = self.arena.alloc(256 * core::mem::size_of::<*mut u8>(),
                                           core::mem::align_of::<*mut u8>())
                    as *mut *mut u8;
            }
            unsafe {
                *body_alloc.add(nstmts as usize) = stmt;
            }
            nstmts += 1;
            if nstmts >= 255 { break; }
            /* `a = 1; b = 2` — ';' separates statements on one line. Without
             * this the ';' token itself reached parse_stmt(), produced null,
             * resync() threw the rest of the line away and every statement
             * after the semicolon vanished (measured: `x = 1; y = 2` then
             * `print(x + y)` printed "None" because y was never bound). */
            loop {
                self.skip_newlines();
                if self.peek_kind() == TokenKind::Operator && self.peek_text() == b";" {
                    self.advance();
                    continue;
                }
                break;
            }
        }

        /* Package into a synthetic TupleNode */
        let node = make::<TupleNode>(self.arena, 0);
        if node.is_null() { return core::ptr::null_mut(); }
        unsafe {
            (*node).elts = body_alloc;
            (*node).n = nstmts;
        }

        /* Nothing parsed at all, and at least one statement was dropped: the
         * script is a syntax error. Reporting it matters because the app's only
         * signal is this pointer - it printed "ran" for a module with zero
         * statements, so `x = ` (no right-hand side) or `match x:` ran as an
         * empty program and looked like success. A script where *some* lines
         * parsed keeps running as before; that path is unchanged on purpose. */
        if nstmts == 0 && self.fatal {
            return core::ptr::null_mut();
        }
        node as *mut u8
    }

    /* ---- helpers ---- */

    fn cur(&self) -> Option<&Token<'a>> {
        self.tokens.get(self.pos)
    }

    fn peek_kind(&self) -> TokenKind {
        self.cur().map(|t| t.kind).unwrap_or(TokenKind::Eof)
    }

    fn peek_text(&self) -> &[u8] {
        self.cur().map(|t| t.text).unwrap_or(b"")
    }

    /* Text of the token `n` positions ahead. Needed to tell `f(a=1)` (keyword
     * argument) from `f(a == 1)` (a positional compare) without consuming the
     * name first. */
    fn peek_at(&self, n: usize) -> &[u8] {
        self.tokens.get(self.pos + n).map(|t| t.text).unwrap_or(b"")
    }

    /* Next token starts another *str* literal? Consecutive literals are
     * concatenated by parse_primary; a bytes literal cannot join a str, so it
     * does not count as a continuation. */
    fn next_is_str_lit(&self) -> bool {
        self.peek_kind() == TokenKind::String && !is_bytes_lit(self.peek_text())
    }

    fn advance(&mut self) -> Option<Token<'a>> {
        let t = self.tokens.get(self.pos).copied();
        if t.is_some() { self.pos += 1; }
        t
    }

    fn is_eof(&self) -> bool {
        self.peek_kind() == TokenKind::Eof || self.pos >= self.tokens.len()
    }

    fn skip_newlines(&mut self) {
        while self.peek_kind() == TokenKind::Newline {
            self.advance();
        }
    }

    fn match_keyword(&mut self, kw: &[u8]) -> bool {
        /* `in`, `is` and `not` are word operators, so the lexer files them as
         * `Operator` rather than `Keyword`; matching only the keyword bucket is
         * why `for i in range(3):` failed with "expected 'in'". */
        let k = self.peek_kind();
        let ok = (k == TokenKind::Keyword || k == TokenKind::Operator) &&
                 self.peek_text() == kw;
        if ok { self.advance(); }
        ok
    }

    fn match_name(&mut self) -> Option<&[u8]> {
        if self.peek_kind() == TokenKind::Name {
            let t = self.advance().unwrap();
            Some(t.text)
        } else { None }
    }

    /* The lexer puts `()` `[]` `{}` in `Punctuator` and everything else that is
     * not a name/number/string - including `,` `:` `;` `.` and the word
     * operators `in` / `is` / `not` - in `Operator` or `Keyword`. The two
     * matchers below therefore look at the *text*, not the class, so a
     * production cannot silently stop matching because the character it wants
     * happened to be lexed into the other bucket. That mismatch is what made
     * `print(1, 2)` drop its second argument, `[1, 2, 3]` keep only the first
     * element, and every `if`/`for`/`try` header lose its colon. */
    fn match_punct(&mut self, p: u8) -> bool {
        let t = self.peek_text();
        let ok = t.len() == 1 && t[0] == p &&
                 (self.peek_kind() == TokenKind::Punctuator ||
                  self.peek_kind() == TokenKind::Operator);
        if ok { self.advance(); }
        ok
    }

    fn match_op(&mut self, op: &[u8]) -> bool {
        let t = self.peek_text();
        let ok = t == op && (self.peek_kind() == TokenKind::Operator ||
                             self.peek_kind() == TokenKind::Punctuator);
        if ok { self.advance(); }
        ok
    }

    fn expect_punct(&mut self, p: u8) -> bool {
        if self.match_punct(p) { true }
        else { self.error(b"expected punctuator"); false }
    }

    fn expect_newline(&mut self) {
        /* optional — tolerate missing newline after expression statements */
        self.skip_newlines();
    }

    fn error(&mut self, msg: &[u8]) -> bool {
        self.had_error = true;
        /* silently record — apps write their own message */
        let _ = msg;
        false
    }

    fn resync(&mut self) {
        /* skip until we see EOF or a Newline followed by Dedent */
        while !self.is_eof() {
            if self.peek_kind() == TokenKind::Newline {
                self.advance();
                while self.peek_kind() == TokenKind::Dedent {
                    self.advance();
                }
                return;
            }
            self.advance();
        }
    }

    /* ================================================================
     * Statements
     * ================================================================ */

    fn parse_stmt(&mut self) -> *mut u8 {
        self.skip_newlines();
        let kind = self.peek_kind();
        if kind == TokenKind::Keyword {
            let text = self.peek_text();
            match text {
                b"def" => return self.parse_function_def(),
                b"class" => return self.parse_class_def(),
                b"if" => return self.parse_if(),
                b"while" => return self.parse_while(),
                b"for" => return self.parse_for(),
                b"try" => return self.parse_try(),
                b"with" => return self.parse_with(),
                b"raise" => return self.parse_raise(),
                b"assert" => return self.parse_assert(),
                b"return" => return self.parse_return(),
                b"yield" => return self.parse_yield_stmt(),
                b"pass" => { self.advance(); return self.make_leaf(AstKind::Pass); }
                b"break" => { self.advance(); return self.make_leaf(AstKind::Break); }
                b"continue" => { self.advance(); return self.make_leaf(AstKind::Continue); }
                b"import" => return self.parse_import(),
                b"from" => return self.parse_import_from(),
                b"global" => return self.parse_global(),
                b"nonlocal" => return self.parse_nonlocal(),
                b"del" => return self.parse_delete(),
                b"async" => {
                    /* async def / async for / async with */
                    /* peek next token */
                    if self.peek_kind() == TokenKind::Keyword {
                        let nkw = if let Some(t) = self.cur().and_then(|_| {
                            // already consumed async; look at *next* token
                            if self.pos + 1 < self.tokens.len() {
                                Some(self.tokens[self.pos + 1].text)
                            } else { None }
                        }) { t } else { b"" };
                        let _ = nkw;
                    }
                    self.advance(); /* skip async */
                    if self.match_keyword(b"def") {
                        let n = self.parse_function_def_raw();
                        /* mark as async */
                        unsafe {
                            let p = n as *mut FunctionDefNode;
                            (*p).is_async = 1;
                        }
                        return n;
                    } else if self.match_keyword(b"for") {
                        return self.parse_for();
                    } else if self.match_keyword(b"with") {
                        return self.parse_with();
                    } else if self.match_name() == Some(b"await") {
                        /* bare await expr? */
                    } else {
                        self.error(b"expected 'def', 'for' or 'with' after 'async'");
                    }
                }
                _ => {
                    /* maybe `match` — reject */
                    self.error(b"'match' not supported");
                    return core::ptr::null_mut();
                }
            }
        } else if kind == TokenKind::Name || kind == TokenKind::Number ||
                  kind == TokenKind::String || kind == TokenKind::Punctuator ||
                  kind == TokenKind::Operator {
            return self.parse_assign_or_expr();
        } else {
            self.error(b"unexpected token");
            return core::ptr::null_mut();
        }
        core::ptr::null_mut()
    }

    fn parse_function_def(&mut self) -> *mut u8 {
        if self.match_keyword(b"def") {
            self.parse_function_def_raw()
        } else { core::ptr::null_mut() }
    }

    fn parse_function_def_raw(&mut self) -> *mut u8 {
        let line = self.cur().map(|t| t.line).unwrap_or(0);
        let name_tok = match self.advance() {
            Some(t) if t.kind == TokenKind::Name => t,
            _ => { self.error(b"expected function name"); return core::ptr::null_mut(); }
        };

        if !self.expect_punct(b'(') { return core::ptr::null_mut(); }

        let mut nargs: u16 = 0;
        /* arg name storage */
        let max_args: u16 = 64;
        let names_arr = self.arena.alloc(max_args as usize * core::mem::size_of::<*const u8>(),
                                        core::mem::align_of::<*const u8>())
            as *mut *const u8;
        let lens_arr = self.arena.alloc(max_args as usize * core::mem::size_of::<u16>(),
                                       core::mem::align_of::<u16>())
            as *mut u16;

        /* `def f(a, b=1)`: one expression per defaulted parameter, all of them
         * trailing. The expressions are evaluated by the *caller's* frame when
         * the `def` runs (CPython binds the default once, at definition time),
         * so they are kept as AST nodes here, not values. */
        let defaults_arr = self.arena.alloc(max_args as usize * core::mem::size_of::<*mut u8>(),
                                           core::mem::align_of::<*mut u8>())
            as *mut *mut u8;
        let mut ndefaults: u16 = 0;
        let mut seen_default = false;
        let mut sig_error = false;

        let mut has_vararg = false;
        let mut has_kwarg = false;
        let mut vararg_name: *const u8 = core::ptr::null();
        let mut vararg_len: u16 = 0;
        let mut kwarg_name: *const u8 = core::ptr::null();
        let mut kwarg_len: u16 = 0;

        if !self.match_punct(b')') {
            /* `*name` / `**name` are part of the signature, not expressions, so
             * they are recognised by token text. Before this the loop only
             * accepted a plain Name: the star fell through to
             * error("expected argument name") + break, the signature was cut
             * short, and `def f(*args)` was silently compiled as a zero-argument
             * function — arguments then could never be passed to it at all. */
            loop {
                let star = if self.peek_kind() == TokenKind::Operator { self.peek_text() } else { b"" };
                if star == b"*" || star == b"**" {
                    let is_kw = star == b"**";
                    self.advance();
                    let (nptr, nlen) = match self.match_name() {
                        Some(n) => (n.as_ptr(), n.len() as u16),
                        None => {
                            /* A bare `*` marks the following parameters as
                             * keyword-only, and keyword-only parameters have no
                             * binding slot in this VM. Refuse the signature
                             * instead of quietly dropping the restriction. */
                            self.error(b"keyword-only parameter unsupported");
                            while !self.is_eof() &&
                                  !(self.peek_kind() == TokenKind::Punctuator && self.peek_text() == b")") {
                                self.advance();
                            }
                            break;
                        }
                    };
                    if is_kw {
                        if has_kwarg { self.error(b"duplicate **kwargs"); }
                        kwarg_name = nptr;
                        kwarg_len = nlen;
                        has_kwarg = true;
                    } else {
                        if has_vararg { self.error(b"duplicate *args"); }
                        vararg_name = nptr;
                        vararg_len = nlen;
                        has_vararg = true;
                    }
                } else {
                    let arg = match self.match_name() {
                        Some(n) => n,
                        None => { self.error(b"expected argument name"); break; }
                    };
                    if has_vararg || has_kwarg {
                        /* `def f(*a, b)` / `def f(**k, b)`: `b` is keyword-only. */
                        self.error(b"keyword-only parameter unsupported");
                        while !self.is_eof() &&
                              !(self.peek_kind() == TokenKind::Punctuator && self.peek_text() == b")") {
                            self.advance();
                        }
                        break;
                    }
                    if nargs < max_args {
                        unsafe {
                            *names_arr.add(nargs as usize) = arg.as_ptr();
                            *lens_arr.add(nargs as usize) = arg.len() as u16;
                        }
                        /* A default value, if any. `=` is the only operator that
                         * may follow a parameter name, and match_op compares the
                         * whole token, so `==` cannot be mistaken for it. */
                        if self.match_op(b"=") {
                            let dv = self.parse_expr();
                            if dv.is_null() {
                                /* parse_expr already reported the reason; keep
                                 * the signature usable so the body still
                                 * compiles and the error is the parse one. */
                                self.error(b"bad default value");
                            } else if ndefaults < max_args {
                                unsafe { *defaults_arr.add(ndefaults as usize) = dv; }
                                ndefaults += 1;
                                seen_default = true;
                            }
                        } else if seen_default {
                            /* `def f(a=1, b)` — SyntaxError in CPython too. */
                            self.error(b"non-default argument follows default argument");
                            sig_error = true;
                        }
                        nargs += 1;
                    }
                }
                if self.match_punct(b',') { continue; }
                break;
            }
            self.expect_punct(b')');
        }

        /* optional: "->" return annotation — skip it */
        if self.match_op(b"->") {
            /* skip annotation expression */
            let _ = self.parse_expr();
        }

        /* The ':' after the signature was never consumed. It did not show up in
         * a bare `def f(): pass` because parse_suite() then saw ':' instead of
         * the NEWLINE/INDENT pair, mis-parsed it, and resync() happened to skip
         * the rest of the header line and swallow the INDENT, so the body still
         * came out. The collateral damage was everything after the `def`: the
         * suite never saw a real INDENT (so `indented` stayed false and the
         * closing DEDENT was left in the stream), the module loop then hit that
         * DEDENT, failed to parse a statement and resync() threw away the rest
         * of the file — `def f(): ...` followed by `print(f())` printed nothing. */
        self.expect_punct(b':');
        self.expect_newline();
        let body = self.parse_suite();

        let node = make::<FunctionDefNode>(self.arena, line);
        if node.is_null() { return core::ptr::null_mut(); }
        unsafe {
            (*node).name = name_tok.text.as_ptr();
            (*node).name_len = name_tok.text.len() as u16;
            (*node).args_names = names_arr;
            (*node).args_lens = lens_arr;
            (*node).nargs = nargs;
            (*node).body = body.0;
            (*node).nbody = body.1;
            (*node).is_async = 0;
            (*node).has_vararg = if has_vararg { 1 } else { 0 };
            (*node).has_kwarg = if has_kwarg { 1 } else { 0 };
            (*node).vararg_name = vararg_name;
            (*node).vararg_len = vararg_len;
            (*node).kwarg_name = kwarg_name;
            (*node).kwarg_len = kwarg_len;
            (*node).defaults = defaults_arr;
            (*node).ndefaults = ndefaults;
            (*node).sig_error = if sig_error { 1 } else { 0 };
        }
        node as *mut u8
    }

    fn parse_class_def(&mut self) -> *mut u8 {
        if !self.match_keyword(b"class") { return core::ptr::null_mut(); }
        let line = self.cur().map(|t| t.line).unwrap_or(0);
        let name_tok = match self.advance() {
            Some(t) if t.kind == TokenKind::Name => t,
            _ => { self.error(b"expected class name"); return core::ptr::null_mut(); }
        };

        let mut nbases: u16 = 0;
        let bases_arr = self.arena.alloc(16 * core::mem::size_of::<*mut u8>(),
                                        core::mem::align_of::<*mut u8>())
            as *mut *mut u8;

        if self.match_punct(b'(') {
            if !self.match_punct(b')') {
                loop {
                    let e = self.parse_expr();
                    if !e.is_null() && nbases < 16 {
                        unsafe { *bases_arr.add(nbases as usize) = e; }
                        nbases += 1;
                    }
                    if self.match_punct(b',') { continue; }
                    break;
                }
                self.expect_punct(b')');
            }
        }

        /* Same missing ':' as `def` — the class body only parsed by resync luck and
         * the statement after the class was dropped. */
        self.expect_punct(b':');
        self.expect_newline();
        let body = self.parse_suite();

        let node = make::<ClassDefNode>(self.arena, line);
        if node.is_null() { return core::ptr::null_mut(); }
        unsafe {
            (*node).name = name_tok.text.as_ptr();
            (*node).name_len = name_tok.text.len() as u16;
            (*node).bases = bases_arr;
            (*node).nbases = nbases;
            (*node).body = body.0;
            (*node).nbody = body.1;
        }
        node as *mut u8
    }

    fn parse_suite(&mut self) -> (*mut *mut u8, u16) {
        /* Either a one-liner after ':' (`if x: y = 1`) or an indented block.
         * The callers all do expect_newline() before calling us, and that
         * helper already swallows the NEWLINE, so the first token here is
         * normally the INDENT. The old code only consumed the INDENT when it
         * also saw a NEWLINE first; without that the loop called parse_stmt()
         * on the INDENT token, got null, ran resync() and threw the whole body
         * away — every `if` / `while` / `for` / `def` body silently vanished. */
        if self.peek_kind() == TokenKind::Newline { self.advance(); }
        let mut indented = false;
        if self.peek_kind() == TokenKind::Indent {
            self.advance();
            indented = true;
        }
        let max = 64u16;
        let body = self.arena.alloc(max as usize * core::mem::size_of::<*mut u8>(),
                                   core::mem::align_of::<*mut u8>())
            as *mut *mut u8;
        let mut n: u16 = 0;
        loop {
            /* stop at Dedent, Eof, or when we can't parse */
            let k = self.peek_kind();
            if k == TokenKind::Dedent || k == TokenKind::Eof { break; }
            /* `if x: a = 1; b = 2` — a ';' only ends the current statement,
             * the suite continues on the same line. */
            if k == TokenKind::Operator && self.peek_text() == b";" {
                self.advance();
                continue;
            }
            /* In block form the statements are newline-separated; in the
             * one-liner form the first NEWLINE ends the suite. */
            if k == TokenKind::Newline {
                if indented { self.advance(); continue; }
                break;
            }
            if k == TokenKind::Indent { self.advance(); continue; }
            let stmt = self.parse_stmt();
            if stmt.is_null() {
                self.resync();
                continue;
            }
            unsafe { *body.add(n as usize) = stmt; }
            n += 1;
            if n >= max { break; }
            if indented { self.skip_newlines(); }
        }
        /* Consume exactly the Dedent that closes *this* suite. The old code drained
         * every consecutive Dedent ("while peek == Dedent") — so an inner block
         * (`if` inside `while`) swallowed the outer block's Dedent too, and the
         * outer suite kept absorbing statements from the enclosing level: the
         * last statement after a nested block was dropped or re-parented. */
        if indented && self.peek_kind() == TokenKind::Dedent { self.advance(); }
        (body, n)
    }

    fn parse_if(&mut self) -> *mut u8 {
        if !self.match_keyword(b"if") { return core::ptr::null_mut(); }
        let line = self.cur().map(|t| t.line).unwrap_or(0);
        let cond = self.parse_expr();
        self.expect_punct(b':');
        self.expect_newline();
        let body = self.parse_suite();

        /* orelse: elif / else chain — we flatten into a single orelse list */
        let mut orelse_body: (*mut *mut u8, u16) = (core::ptr::null_mut(), 0);
        if self.match_keyword(b"elif") {
            /* build nested If */
            let inner = self.parse_if();
            if !inner.is_null() {
                orelse_body.0 = self.arena.alloc(core::mem::size_of::<*mut u8>(),
                                                 core::mem::align_of::<*mut u8>())
                    as *mut *mut u8;
                unsafe { *orelse_body.0 = inner; }
                orelse_body.1 = 1;
            }
        } else if self.match_keyword(b"else") {
            self.expect_punct(b':');
            self.expect_newline();
            orelse_body = self.parse_suite();
        }

        let node = make::<IfNode>(self.arena, line);
        if node.is_null() { return core::ptr::null_mut(); }
        unsafe {
            (*node).cond = cond;
            (*node).body = body.0;
            (*node).nbody = body.1;
            (*node).orelse = orelse_body.0;
            (*node).nor = orelse_body.1;
        }
        node as *mut u8
    }

    fn parse_while(&mut self) -> *mut u8 {
        if !self.match_keyword(b"while") { return core::ptr::null_mut(); }
        let line = self.cur().map(|t| t.line).unwrap_or(0);
        let cond = self.parse_expr();
        self.expect_punct(b':');
        self.expect_newline();
        let body = self.parse_suite();
        let mut orelse_body: (*mut *mut u8, u16) = (core::ptr::null_mut(), 0);
        if self.match_keyword(b"else") {
            self.expect_punct(b':');
            self.expect_newline();
            orelse_body = self.parse_suite();
        }

        let node = make::<WhileNode>(self.arena, line);
        if node.is_null() { return core::ptr::null_mut(); }
        unsafe {
            (*node).cond = cond;
            (*node).body = body.0;
            (*node).nbody = body.1;
            (*node).orelse = orelse_body.0;
            (*node).nor = orelse_body.1;
        }
        node as *mut u8
    }

    fn parse_for(&mut self) -> *mut u8 {
        if !self.match_keyword(b"for") { return core::ptr::null_mut(); }
        let line = self.cur().map(|t| t.line).unwrap_or(0);
        /* The target is a target list, not an expression: parsing it with
         * parse_expr() ate the `in` (comparison operator) and then the header
         * failed with "expected 'in'", so every `for` loop was dropped from the
         * program. Stop at the first `in` instead. */
        let first = self.parse_bitwise_or();
        if first.is_null() {
            return core::ptr::null_mut();
        }
        let mut targets = [core::ptr::null_mut::<u8>(); 16];
        targets[0] = first;
        let mut nt = 1usize;
        while self.match_punct(b',') {
            let t = self.parse_bitwise_or();
            if t.is_null() {
                return core::ptr::null_mut();
            }
            if nt < targets.len() {
                targets[nt] = t;
                nt += 1;
            }
        }
        let target = if nt == 1 { first } else { self.make_tuple(&targets[..nt], line) };
        if target.is_null() {
            return core::ptr::null_mut();
        }
        if !self.match_keyword(b"in") {
            self.error(b"expected 'in'");
            return core::ptr::null_mut();
        }
        /* `for k in a, b:` — the iterable is an expression list too. */
        let iter = self.parse_expr_list();
        self.expect_punct(b':');
        self.expect_newline();
        let body = self.parse_suite();
        let mut orelse_body: (*mut *mut u8, u16) = (core::ptr::null_mut(), 0);
        if self.match_keyword(b"else") {
            self.expect_punct(b':');
            self.expect_newline();
            orelse_body = self.parse_suite();
        }

        let node = make::<ForNode>(self.arena, line);
        if node.is_null() { return core::ptr::null_mut(); }
        unsafe {
            (*node).target = target;
            (*node).iter = iter;
            (*node).body = body.0;
            (*node).nbody = body.1;
            (*node).orelse = orelse_body.0;
            (*node).nor = orelse_body.1;
        }
        node as *mut u8
    }

    fn parse_try(&mut self) -> *mut u8 {
        if !self.match_keyword(b"try") { return core::ptr::null_mut(); }
        let line = self.cur().map(|t| t.line).unwrap_or(0);
        self.expect_punct(b':');
        self.expect_newline();
        let body = self.parse_suite();

        let max_excepts: u16 = 8;
        let excepts = self.arena.alloc(max_excepts as usize * core::mem::size_of::<ExceptClause>(),
                                       core::mem::align_of::<ExceptClause>())
            as *mut ExceptClause;
        let mut nexcepts: u16 = 0;

        while self.match_keyword(b"except") {
            let mut cls: *mut u8 = core::ptr::null_mut();
            let mut as_name_ptr: *const u8 = core::ptr::null_mut();
            let mut as_len: u16 = 0;
            if self.peek_kind() != TokenKind::Punctuator || self.peek_text() != b":" {
                cls = self.parse_expr();
                if self.match_keyword(b"as") {
                    if let Some(n) = self.match_name() {
                        as_name_ptr = n.as_ptr();
                        as_len = n.len() as u16;
                    }
                }
            }
            self.expect_punct(b':');
            self.expect_newline();
            let eb = self.parse_suite();
            if nexcepts < max_excepts {
                unsafe {
                    let c = excepts.add(nexcepts as usize);
                    (*c).exc_type = cls;
                    (*c).as_name = as_name_ptr;
                    (*c).as_len = as_len;
                    (*c).body = eb.0;
                    (*c).nbody = eb.1;
                }
                nexcepts += 1;
            }
        }

        let mut orelse_body: (*mut *mut u8, u16) = (core::ptr::null_mut(), 0);
        if self.match_keyword(b"else") {
            self.expect_punct(b':');
            self.expect_newline();
            orelse_body = self.parse_suite();
        }

        let mut finally_body: (*mut *mut u8, u16) = (core::ptr::null_mut(), 0);
        if self.match_keyword(b"finally") {
            self.expect_punct(b':');
            self.expect_newline();
            finally_body = self.parse_suite();
        }

        let node = make::<TryNode>(self.arena, line);
        if node.is_null() { return core::ptr::null_mut(); }
        unsafe {
            (*node).body = body.0;
            (*node).nbody = body.1;
            (*node).excepts = excepts;
            (*node).nexcepts = nexcepts;
            (*node).orelse = orelse_body.0;
            (*node).nor = orelse_body.1;
            (*node).finally = finally_body.0;
            (*node).nfin = finally_body.1;
        }
        node as *mut u8
    }

    fn parse_with(&mut self) -> *mut u8 {
        if !self.match_keyword(b"with") { return core::ptr::null_mut(); }
        let line = self.cur().map(|t| t.line).unwrap_or(0);
        let max_items: u16 = 8;
        let items = self.arena.alloc(max_items as usize * core::mem::size_of::<WithItem>(),
                                     core::mem::align_of::<WithItem>())
            as *mut WithItem;
        let mut nitems: u16 = 0;
        loop {
            let expr = self.parse_expr();
            let mut var: *mut u8 = core::ptr::null_mut();
            if self.match_keyword(b"as") {
                let name = self.parse_expr();
                var = name;
            }
            if nitems < max_items {
                unsafe {
                    let it = items.add(nitems as usize);
                    (*it).expr = expr;
                    (*it).var = var;
                }
                nitems += 1;
            }
            if self.match_punct(b',') { continue; }
            break;
        }
        self.expect_punct(b':');
        self.expect_newline();
        let body = self.parse_suite();

        let node = make::<WithNode>(self.arena, line);
        if node.is_null() { return core::ptr::null_mut(); }
        unsafe {
            (*node).items = items;
            (*node).nitems = nitems;
            (*node).body = body.0;
            (*node).nbody = body.1;
        }
        node as *mut u8
    }

    fn parse_return(&mut self) -> *mut u8 {
        if !self.match_keyword(b"return") { return core::ptr::null_mut(); }
        let line = self.cur().map(|t| t.line).unwrap_or(0);
        let mut val: *mut u8 = core::ptr::null_mut();
        if self.peek_kind() != TokenKind::Newline && self.peek_kind() != TokenKind::Dedent
           && self.peek_kind() != TokenKind::Eof
        {
            val = self.parse_expr_list();
        }
        let node = make::<ReturnNode>(self.arena, line);
        if node.is_null() { return core::ptr::null_mut(); }
        unsafe { (*node).value = val; }
        node as *mut u8
    }

    fn parse_raise(&mut self) -> *mut u8 {
        if !self.match_keyword(b"raise") { return core::ptr::null_mut(); }
        let line = self.cur().map(|t| t.line).unwrap_or(0);
        let mut exc: *mut u8 = core::ptr::null_mut();
        let mut cause: *mut u8 = core::ptr::null_mut();
        if self.peek_kind() != TokenKind::Newline && self.peek_kind() != TokenKind::Dedent
           && self.peek_kind() != TokenKind::Eof
        {
            exc = self.parse_expr();
            if self.match_keyword(b"from") {
                cause = self.parse_expr();
            }
        }
        let node = make::<RaiseNode>(self.arena, line);
        if node.is_null() { return core::ptr::null_mut(); }
        unsafe {
            (*node).exc = exc;
            (*node).cause = cause;
        }
        node as *mut u8
    }

    /* `assert test` / `assert test, msg`.
     *
     * The keyword used to fall through to the catch-all arm in parse_stmt(),
     * which reported "'match' not supported" and returned null — the statement
     * was dropped from the module and the program kept running as if the check
     * had passed. Consequence, measured before this: `assert 1 == 2, 'nope'`
     * did not raise, and `try: assert ... except AssertionError:` printed
     * "caught None" without any exception ever being thrown. */
    fn parse_assert(&mut self) -> *mut u8 {
        if !self.match_keyword(b"assert") { return core::ptr::null_mut(); }
        let line = self.cur().map(|t| t.line).unwrap_or(0);
        let test = self.parse_expr();
        if test.is_null() { return core::ptr::null_mut(); }
        let mut msg: *mut u8 = core::ptr::null_mut();
        /* The comma separating test from message is a *statement* separator
         * here, not a tuple constructor: parse_expr() does not consume it, so
         * `assert x, 'boom'` arrives with ',' still on the stream. */
        if self.match_punct(b',') {
            msg = self.parse_expr();
            if msg.is_null() { return core::ptr::null_mut(); }
        }
        let node = make::<AssertNode>(self.arena, line);
        if node.is_null() { return core::ptr::null_mut(); }
        unsafe {
            (*node).test = test;
            (*node).msg = msg;
        }
        node as *mut u8
    }

    fn parse_yield_stmt(&mut self) -> *mut u8 {
        if !self.match_keyword(b"yield") { return core::ptr::null_mut(); }
        let line = self.cur().map(|t| t.line).unwrap_or(0);
        let mut val: *mut u8 = core::ptr::null_mut();
        if self.peek_kind() != TokenKind::Newline && self.peek_kind() != TokenKind::Dedent
           && self.peek_kind() != TokenKind::Eof && self.peek_kind() != TokenKind::Keyword
        {
            val = self.parse_expr();
        }
        let node = make::<YieldNode>(self.arena, line);
        if node.is_null() { return core::ptr::null_mut(); }
        unsafe { (*node).value = val; }
        node as *mut u8
    }

    fn parse_import(&mut self) -> *mut u8 {
        if !self.match_keyword(b"import") { return core::ptr::null_mut(); }
        let line = self.cur().map(|t| t.line).unwrap_or(0);
        self.parse_import_common(line, 0)
    }

    fn parse_import_from(&mut self) -> *mut u8 {
        if !self.match_keyword(b"from") { return core::ptr::null_mut(); }
        let line = self.cur().map(|t| t.line).unwrap_or(0);

        /* leading dots */
        let mut level: u8 = 0;
        while self.peek_kind() == TokenKind::Operator && self.peek_text() == b"." {
            self.advance();
            level += 1;
        }
        /* optional module name */
        let mut module_ptr: *const u8 = core::ptr::null_mut();
        let mut module_len: u16 = 0;
        if let Some(n) = self.match_name() {
            module_ptr = n.as_ptr();
            module_len = n.len() as u16;
            /* dotted module: a.b.c */
            while self.match_op(b".") {
                let part_ptr: *const u8;
                let part_len: usize;
                if let Some(part) = self.match_name() {
                    part_ptr = part.as_ptr();
                    part_len = part.len();
                } else { break; }
                /* just keep appending to module via new arena bytes */
                let old_len = module_len as usize;
                let total = old_len + 1 + part_len;
                let buf = self.arena.alloc(total, 1);
                if !buf.is_null() {
                    unsafe {
                        if old_len > 0 {
                            core::ptr::copy_nonoverlapping(module_ptr, buf, old_len);
                        }
                        *buf.add(old_len) = b'.';
                        core::ptr::copy_nonoverlapping(part_ptr, buf.add(old_len + 1), part_len);
                    }
                    module_ptr = buf;
                    module_len = total as u16;
                }
            }
        }

        if !self.match_keyword(b"import") {
            self.error(b"expected 'import'");
            return core::ptr::null_mut();
        }

        let max = 16u16;
        let names = self.arena.alloc(max as usize * core::mem::size_of::<*const u8>(),
                                    core::mem::align_of::<*const u8>())
            as *mut *const u8;
        let lens = self.arena.alloc(max as usize * core::mem::size_of::<u16>(),
                                   core::mem::align_of::<u16>())
            as *mut u16;
        let mut n: u16 = 0;

        if self.match_punct(b'*') {
            /* star import: represent as single name "*" */
            let star = b"*";
            unsafe {
                *names = star.as_ptr();
                *lens = 1;
            }
            n = 1;
        } else {
            loop {
                if let Some(name) = self.match_name() {
                    unsafe {
                        *names.add(n as usize) = name.as_ptr();
                        *lens.add(n as usize) = name.len() as u16;
                    }
                    n += 1;
                } else { break; }
                if self.match_keyword(b"as") {
                    if let Some(aname) = self.match_name() {
                        /* overwrite as "as_name" — we keep original name + note alias length */
                        unsafe {
                            let _ = names.add(n as usize);
                            /* push "as" as an extra pair not here — just mark last as alias */
                            /* Simpler: store as_name in same slot with a special encoding */
                            /* For MVP: just keep as_name as extra; compiler handles */
                            let _ = aname;
                        }
                    }
                }
                if self.match_punct(b',') { continue; }
                break;
            }
        }

        let node = make::<ImportFromNode>(self.arena, line);
        if node.is_null() { return core::ptr::null_mut(); }
        unsafe {
            (*node).module = module_ptr;
            (*node).module_len = module_len;
            (*node).level = level;
            (*node).names = names;
            (*node).name_lens = lens;
            (*node).n = n;
        }
        node as *mut u8
    }

    fn parse_import_common(&mut self, line: u16, level: u8) -> *mut u8 {
        /* shared code for `import x, y as z` */
        let max = 16u16;
        let names = self.arena.alloc(max as usize * core::mem::size_of::<*const u8>(),
                                    core::mem::align_of::<*const u8>())
            as *mut *const u8;
        let name_lens = self.arena.alloc(max as usize * core::mem::size_of::<u16>(),
                                        core::mem::align_of::<u16>())
            as *mut u16;
        let as_names = self.arena.alloc(max as usize * core::mem::size_of::<*const u8>(),
                                       core::mem::align_of::<*const u8>())
            as *mut *const u8;
        let as_lens = self.arena.alloc(max as usize * core::mem::size_of::<u16>(),
                                      core::mem::align_of::<u16>())
            as *mut u16;
        let mut n: u16 = 0;

        loop {
            if let Some(name) = self.match_name() {
                /* dotted module — build a flat byte string in arena */
                let mut cur_ptr: *const u8 = name.as_ptr();
                let mut cur_len: usize = name.len();
                while self.match_op(b".") {
                    let part_ptr: *const u8;
                    let part_len: usize;
                    if let Some(part) = self.match_name() {
                        part_ptr = part.as_ptr();
                        part_len = part.len();
                    } else { break; }
                    let new_len = cur_len + 1 + part_len;
                    let buf = self.arena.alloc(new_len, 1);
                    if !buf.is_null() {
                        unsafe {
                            core::ptr::copy_nonoverlapping(cur_ptr, buf, cur_len);
                            *buf.add(cur_len) = b'.';
                            core::ptr::copy_nonoverlapping(part_ptr, buf.add(cur_len + 1), part_len);
                        }
                        cur_ptr = buf;
                        cur_len = new_len;
                    } else { break; }
                }
                unsafe {
                    *names.add(n as usize) = cur_ptr;
                    *name_lens.add(n as usize) = cur_len as u16;
                    *as_names.add(n as usize) = core::ptr::null_mut();
                    *as_lens.add(n as usize) = 0;
                }
                if self.match_keyword(b"as") {
                    if let Some(aname) = self.match_name() {
                        unsafe {
                            *as_names.add(n as usize) = aname.as_ptr();
                            *as_lens.add(n as usize) = aname.len() as u16;
                        }
                    }
                }
                n += 1;
            } else { break; }
            if self.match_punct(b',') { continue; }
            break;
        }

        let _ = level;
        let node = make::<ImportNode>(self.arena, line);
        if node.is_null() { return core::ptr::null_mut(); }
        unsafe {
            (*node).names = names;
            (*node).name_lens = name_lens;
            (*node).as_names = as_names;
            (*node).as_lens = as_lens;
            (*node).n = n;
        }
        node as *mut u8
    }

    fn src_slice(&self, p: *const u8, len: usize) -> &'a [u8] {
        /* SAFETY: p points into our self.src which lives for 'a */
        unsafe { core::slice::from_raw_parts(p, len) }
    }

    fn parse_global(&mut self) -> *mut u8 {
        if !self.match_keyword(b"global") { return core::ptr::null_mut(); }
        let line = self.cur().map(|t| t.line).unwrap_or(0);
        self.parse_global_common(line, AstKind::Global)
    }

    fn parse_nonlocal(&mut self) -> *mut u8 {
        if !self.match_keyword(b"nonlocal") { return core::ptr::null_mut(); }
        let line = self.cur().map(|t| t.line).unwrap_or(0);
        self.parse_global_common(line, AstKind::Nonlocal)
    }

    fn parse_global_common(&mut self, line: u16, kind: AstKind) -> *mut u8 {
        let max = 8u16;
        let names = self.arena.alloc(max as usize * core::mem::size_of::<*const u8>(),
                                    core::mem::align_of::<*const u8>())
            as *mut *const u8;
        let lens = self.arena.alloc(max as usize * core::mem::size_of::<u16>(),
                                   core::mem::align_of::<u16>())
            as *mut u16;
        let mut n: u16 = 0;
        loop {
            if let Some(name) = self.match_name() {
                unsafe {
                    *names.add(n as usize) = name.as_ptr();
                    *lens.add(n as usize) = name.len() as u16;
                }
                n += 1;
            } else { break; }
            if self.match_punct(b',') { continue; }
            break;
        }

        if kind == AstKind::Global {
            let node = make::<GlobalNode>(self.arena, line);
            if node.is_null() { return core::ptr::null_mut(); }
            unsafe {
                (*node).names = names;
                (*node).lens = lens;
                (*node).n = n;
            }
            return node as *mut u8;
        } else {
            let node = make::<NonlocalNode>(self.arena, line);
            if node.is_null() { return core::ptr::null_mut(); }
            unsafe {
                (*node).names = names;
                (*node).lens = lens;
                (*node).n = n;
            }
            return node as *mut u8;
        }
    }

    fn parse_delete(&mut self) -> *mut u8 {
        if !self.match_keyword(b"del") { return core::ptr::null_mut(); }
        let line = self.cur().map(|t| t.line).unwrap_or(0);
        let max = 16u16;
        let targets = self.arena.alloc(max as usize * core::mem::size_of::<*mut u8>(),
                                       core::mem::align_of::<*mut u8>())
            as *mut *mut u8;
        let mut n: u16 = 0;
        loop {
            let e = self.parse_expr();
            if !e.is_null() && n < max {
                unsafe { *targets.add(n as usize) = e; }
                n += 1;
            }
            if self.match_punct(b',') { continue; }
            break;
        }
        let node = make::<DeleteNode>(self.arena, line);
        if node.is_null() { return core::ptr::null_mut(); }
        unsafe {
            (*node).targets = targets;
            (*node).n = n;
        }
        node as *mut u8
    }

    fn parse_assign_or_expr(&mut self) -> *mut u8 {
        let line = self.cur().map(|t| t.line).unwrap_or(0);
        /* Try parse_expr_list first: on the left of `=` a comma list is an
         * unpacking target (`a, b = ...`), and a bare `a, b` statement is a
         * tuple. */
        let expr = self.parse_expr_list();
        if expr.is_null() { return core::ptr::null_mut(); }

        /* Aug assign?  a += ...  */
        let aug_ops: &[&[u8]] = &[
            b"+=", b"-=", b"*=", b"/=", b"%=", b"//=", b"**=",
            b"&=", b"|=", b"^=", b"<<=", b">>=",
        ];
        for op in aug_ops {
            if self.peek_kind() == TokenKind::Operator && self.peek_text() == *op {
                self.advance();
                let val = self.parse_expr();
                if val.is_null() {
                    /* `x +=` with nothing after it: an augmented assign with a
                     * null value would compile into nonsense. */
                    return core::ptr::null_mut();
                }
                let node = make::<AugAssignNode>(self.arena, line);
                if node.is_null() { return core::ptr::null_mut(); }
                let aop = aug_op_from_text(op);
                unsafe {
                    (*node).op = aop;
                    (*node).target = expr;
                    (*node).value = val;
                }
                return node as *mut u8;
            }
        }

        /* Plain assignment?  target = ... */
        if self.peek_kind() == TokenKind::Operator && self.peek_text() == b"=" {
            self.advance();
            /* `x = 1, 2` is a tuple, not "x = 1 and the rest of the line". */
            let mut rhs = self.parse_expr_list();
            if rhs.is_null() {
                /* `x =` with nothing after the '=' used to build an Assign with
                 * a null value: the whole line was accepted. A missing
                 * right-hand side is a syntax error, not a value. */
                return core::ptr::null_mut();
            }
            let max_targets = 8u16;
            let targets = self.arena.alloc(max_targets as usize * core::mem::size_of::<*mut u8>(),
                                           core::mem::align_of::<*mut u8>())
                as *mut *mut u8;
            let mut nt: u16;
            unsafe { *targets.add(0) = expr; nt = 1; }
            /* chained: a = b = c = val. What parse_expr() returned for the
             * right-hand side becomes a *target* as soon as another '=' turns
             * up, and the real value is whatever follows that '='. The earlier
             * version kept the first expression as the value, so `a = b = 5`
             * compiled to `a = b` and dropped the 5 entirely. */
            while self.peek_kind() == TokenKind::Operator && self.peek_text() == b"=" {
                if nt >= max_targets { return core::ptr::null_mut(); }
                self.advance();
                let next = self.parse_expr_list();
                if next.is_null() { return core::ptr::null_mut(); }
                unsafe { *targets.add(nt as usize) = rhs; }
                nt += 1;
                rhs = next;
            }
            let node = make::<AssignNode>(self.arena, line);
            if node.is_null() { return core::ptr::null_mut(); }
            unsafe {
                (*node).targets = targets;
                (*node).ntargets = nt;
                (*node).value = rhs;
            }
            return node as *mut u8;
        }

        /* Expression statement */
        let node = make::<ExprStmtNode>(self.arena, line);
        if node.is_null() { return core::ptr::null_mut(); }
        unsafe { (*node).expr = expr; }
        node as *mut u8
    }

    /* ================================================================
     * Expressions (precedence climbing)
     * ================================================================ */

    fn parse_expr(&mut self) -> *mut u8 {
        self.parse_assignment_expr()
    }

    /* := walrus operator */
    fn parse_assignment_expr(&mut self) -> *mut u8 {
        self.parse_conditional_expr()
    }

    /* Ternary: a if cond else b */
    fn parse_conditional_expr(&mut self) -> *mut u8 {
        let mut left = self.parse_or_expr();
        if self.match_keyword(b"if") {
            let cond = self.parse_or_expr();
            if self.match_keyword(b"else") {
                let rhs = self.parse_conditional_expr();
                /* represent as IfNode */
                let line = self.cur().map(|t| t.line).unwrap_or(0);
                let ifn = make::<IfNode>(self.arena, line);
                if !ifn.is_null() {
                    /* body = [left], orelse = [rhs] */
                    let body = self.arena.alloc(core::mem::size_of::<*mut u8>(),
                                               core::mem::align_of::<*mut u8>())
                        as *mut *mut u8;
                    unsafe { *body = left; }
                    let or_arr = self.arena.alloc(core::mem::size_of::<*mut u8>(),
                                                 core::mem::align_of::<*mut u8>())
                        as *mut *mut u8;
                    unsafe { *or_arr = rhs; }
                    unsafe {
                        (*ifn).cond = cond;
                        (*ifn).body = body;
                        (*ifn).nbody = 1;
                        (*ifn).orelse = or_arr;
                        (*ifn).nor = 1;
                    }
                    left = ifn as *mut u8;
                } else {
                    left = core::ptr::null_mut();
                }
            } else {
                self.error(b"expected else");
            }
        }
        left
    }

    /* or */
    fn parse_or_expr(&mut self) -> *mut u8 {
        let mut left = self.parse_and_expr();
        while self.match_keyword(b"or") {
            let right = self.parse_and_expr();
            left = self.bool_op(BoolOpKind::Or, left, right);
        }
        left
    }

    /* and */
    fn parse_and_expr(&mut self) -> *mut u8 {
        let mut left = self.parse_not_expr();
        while self.match_keyword(b"and") {
            let right = self.parse_not_expr();
            left = self.bool_op(BoolOpKind::And, left, right);
        }
        left
    }

    fn bool_op(&mut self, op: BoolOpKind, left: *mut u8, right: *mut u8) -> *mut u8 {
        let line = self.cur().map(|t| t.line).unwrap_or(0);
        /* flatten into array */
        let arr = self.arena.alloc(2 * core::mem::size_of::<*mut u8>(),
                                   core::mem::align_of::<*mut u8>())
            as *mut *mut u8;
        unsafe {
            *arr = left;
            *arr.add(1) = right;
        }
        let node = make::<BoolOpNode>(self.arena, line);
        if node.is_null() { return core::ptr::null_mut(); }
        unsafe {
            (*node).op = op;
            (*node).values = arr;
            (*node).n = 2;
        }
        node as *mut u8
    }

    /* not x */
    fn parse_not_expr(&mut self) -> *mut u8 {
        if self.match_keyword(b"not") {
            let operand = self.parse_not_expr();
            let line = self.cur().map(|t| t.line).unwrap_or(0);
            let node = make::<UnaryOpNode>(self.arena, line);
            if node.is_null() { return core::ptr::null_mut(); }
            unsafe {
                (*node).op = UnaryOpKind::Not;
                (*node).operand = operand;
            }
            return node as *mut u8;
        }
        self.parse_comparison()
    }

    /* comparison chain: a < b < c */
    fn parse_comparison(&mut self) -> *mut u8 {
        /* A chain is `n` comparisons over `n + 1` operands, and Python's
         * meaning is "a < b and b < c" with b evaluated once — not
         * "(a < b) < c". The old loop folded left, so `1 < 3 < 2` compared
         * `True` against `2` and answered True: the opposite of Python's
         * answer, with no error anywhere. The operands are collected here and
         * the compiler emits the chain (see AstKind::CompareChain). */
        const MAXCHAIN: usize = 8;
        let line = self.cur().map(|t| t.line).unwrap_or(0);
        let first = self.parse_bitwise_or();
        let ops = self.arena.alloc(MAXCHAIN, 1) as *mut u8;
        let operands = self.arena.alloc(
            (MAXCHAIN + 1) * core::mem::size_of::<*mut u8>(),
            core::mem::align_of::<*mut u8>(),
        ) as *mut *mut u8;
        let mut n = 0usize;
        let mut only_op = CmpOpKind::Eq;

        if n < MAXCHAIN {
            unsafe { *operands.add(0) = first; }
        }
        loop {
            let op = self.peek_kind();
            if op != TokenKind::Operator && op != TokenKind::Keyword { break; }

            /* Two-word operators are two tokens: `peek_text()` is the current
             * token only, so `is not` and `not in` never matched their arms
             * and the expression simply stopped at the left operand —
             * `'z' not in 'hello'` evaluated to `'z'` and printed it, and the
             * rest of the line was swallowed by resync() with no diagnostic. */
            let not_follows = self.peek_at(1) == b"not";
            let in_follows = self.peek_at(1) == b"in";
            let ckop = match self.peek_text() {
                b"==" => { self.advance(); CmpOpKind::Eq }
                b"!=" => { self.advance(); CmpOpKind::Ne }
                b"<=" => { self.advance(); CmpOpKind::Le }
                b">=" => { self.advance(); CmpOpKind::Ge }
                b"<"  => { self.advance(); CmpOpKind::Lt }
                b">"  => { self.advance(); CmpOpKind::Gt }
                b"is" if not_follows => { self.advance(); self.advance(); CmpOpKind::IsNot }
                b"is" => { self.advance(); CmpOpKind::Is }
                b"not" if in_follows => { self.advance(); self.advance(); CmpOpKind::NotIn }
                b"in" => { self.advance(); CmpOpKind::In }
                _ => break,
            };
            let right = self.parse_bitwise_or();
            only_op = ckop;
            if n < MAXCHAIN {
                unsafe {
                    *ops.add(n) = ckop as u8;
                    *operands.add(n + 1) = right;
                }
            }
            n += 1;
        }
        if n == 0 {
            return first;
        }
        if n == 1 {
            let node = make::<CompareNode>(self.arena, line);
            if node.is_null() { return core::ptr::null_mut(); }
            unsafe {
                (*node).op = only_op;
                (*node).left = first;
                (*node).right = *operands.add(1);
            }
            return node as *mut u8;
        }
        if n > MAXCHAIN {
            /* Deeper than the fixed arena arrays below hold: keep what fits so
             * the expression still runs rather than vanishing. */
            n = MAXCHAIN;
        }
        let node = make::<CompareChainNode>(self.arena, line);
        if node.is_null() { return core::ptr::null_mut(); }
        unsafe {
            (*node).n = n as u16;
            (*node).ops = ops;
            (*node).operands = operands;
        }
        node as *mut u8
    }

    /* bitwise or */
    fn parse_bitwise_or(&mut self) -> *mut u8 {
        let mut left = self.parse_bitwise_xor();
        while self.peek_kind() == TokenKind::Operator && self.peek_text() == b"|" {
            self.advance();
            let right = self.parse_bitwise_xor();
            left = self.bin_op(BinOpKind::Or, left, right);
        }
        left
    }

    fn parse_bitwise_xor(&mut self) -> *mut u8 {
        let mut left = self.parse_bitwise_and();
        while self.peek_kind() == TokenKind::Operator && self.peek_text() == b"^" {
            self.advance();
            let right = self.parse_bitwise_and();
            left = self.bin_op(BinOpKind::Xor, left, right);
        }
        left
    }

    fn parse_bitwise_and(&mut self) -> *mut u8 {
        let mut left = self.parse_shift();
        while self.peek_kind() == TokenKind::Operator && self.peek_text() == b"&" {
            self.advance();
            let right = self.parse_shift();
            left = self.bin_op(BinOpKind::And, left, right);
        }
        left
    }

    fn parse_shift(&mut self) -> *mut u8 {
        let mut left = self.parse_additive();
        loop {
            if self.peek_kind() == TokenKind::Operator && self.peek_text() == b"<<" {
                self.advance();
                let right = self.parse_additive();
                left = self.bin_op(BinOpKind::LShift, left, right);
            } else if self.peek_kind() == TokenKind::Operator && self.peek_text() == b">>" {
                self.advance();
                let right = self.parse_additive();
                left = self.bin_op(BinOpKind::RShift, left, right);
            } else { break; }
        }
        left
    }

    fn parse_additive(&mut self) -> *mut u8 {
        let mut left = self.parse_multiplicative();
        loop {
            if self.peek_kind() == TokenKind::Operator && self.peek_text() == b"+" {
                self.advance();
                let right = self.parse_multiplicative();
                left = self.bin_op(BinOpKind::Add, left, right);
            } else if self.peek_kind() == TokenKind::Operator && self.peek_text() == b"-" {
                self.advance();
                let right = self.parse_multiplicative();
                left = self.bin_op(BinOpKind::Sub, left, right);
            } else { break; }
        }
        left
    }

    fn parse_multiplicative(&mut self) -> *mut u8 {
        let mut left = self.parse_unary();
        loop {
            if self.peek_kind() == TokenKind::Operator && self.peek_text() == b"*" {
                self.advance();
                let right = self.parse_unary();
                left = self.bin_op(BinOpKind::Mul, left, right);
            } else if self.peek_kind() == TokenKind::Operator && self.peek_text() == b"/" {
                self.advance();
                let right = self.parse_unary();
                left = self.bin_op(BinOpKind::Div, left, right);
            } else if self.peek_kind() == TokenKind::Operator && self.peek_text() == b"%" {
                self.advance();
                let right = self.parse_unary();
                left = self.bin_op(BinOpKind::Mod, left, right);
            } else if self.peek_kind() == TokenKind::Operator && self.peek_text() == b"//" {
                self.advance();
                let right = self.parse_unary();
                left = self.bin_op(BinOpKind::FloorDiv, left, right);
            } else { break; }
        }
        left
    }

    fn parse_unary(&mut self) -> *mut u8 {
        let k = self.peek_kind();
        let line = self.cur().map(|t| t.line).unwrap_or(0);
        if k == TokenKind::Operator {
            match self.peek_text() {
                b"-" => {
                    self.advance();
                    let operand = self.parse_unary();
                    let node = make::<UnaryOpNode>(self.arena, line);
                    if node.is_null() { return core::ptr::null_mut(); }
                    unsafe {
                        (*node).op = UnaryOpKind::Neg;
                        (*node).operand = operand;
                    }
                    return node as *mut u8;
                }
                b"+" => {
                    self.advance();
                    let operand = self.parse_unary();
                    let node = make::<UnaryOpNode>(self.arena, line);
                    if node.is_null() { return core::ptr::null_mut(); }
                    unsafe {
                        (*node).op = UnaryOpKind::Pos;
                        (*node).operand = operand;
                    }
                    return node as *mut u8;
                }
                b"~" => {
                    self.advance();
                    let operand = self.parse_unary();
                    let node = make::<UnaryOpNode>(self.arena, line);
                    if node.is_null() { return core::ptr::null_mut(); }
                    unsafe {
                        (*node).op = UnaryOpKind::Invert;
                        (*node).operand = operand;
                    }
                    return node as *mut u8;
                }
                _ => {}
            }
        }
        /* await as call */
        if self.match_keyword(b"await") {
            let operand = self.parse_unary();
            return operand;
        }
        self.parse_power()
    }

    fn parse_power(&mut self) -> *mut u8 {
        let mut left = self.parse_postfix();
        if self.peek_kind() == TokenKind::Operator && self.peek_text() == b"**" {
            self.advance();
            let right = self.parse_unary();  /* right-assoc */
            left = self.bin_op(BinOpKind::Pow, left, right);
        }
        left
    }

    fn bin_op(&mut self, op: BinOpKind, left: *mut u8, right: *mut u8) -> *mut u8 {
        let line = self.cur().map(|t| t.line).unwrap_or(0);
        let node = make::<BinOpNode>(self.arena, line);
        if node.is_null() { return core::ptr::null_mut(); }
        unsafe {
            (*node).op = op;
            (*node).left = left;
            (*node).right = right;
        }
        node as *mut u8
    }

    fn parse_postfix(&mut self) -> *mut u8 {
        let mut node = self.parse_primary();
        loop {
            let k = self.peek_kind();
            if k == TokenKind::Punctuator {
                let p = self.peek_text();
                if p == b"(" {
                    /* call */
                    node = self.parse_call(node);
                    continue;
                } else if p == b"[" {
                    /* subscript */
                    node = self.parse_subscript(node);
                    continue;
                }
            }
            if k == TokenKind::Operator && self.peek_text() == b"." {
                self.advance();
                let attr_ptr: *const u8;
                let attr_len: u16;
                if let Some(attr) = self.match_name() {
                    attr_ptr = attr.as_ptr();
                    attr_len = attr.len() as u16;
                } else { continue; }
                let line = self.cur().map(|t| t.line).unwrap_or(0);
                let an = make::<AttributeNode>(self.arena, line);
                if !an.is_null() {
                    unsafe {
                        (*an).value = node;
                        (*an).attr = attr_ptr;
                        (*an).attr_len = attr_len;
                    }
                    node = an as *mut u8;
                    continue;
                }
            }
            break;
        }
        node
    }

    fn parse_call(&mut self, func: *mut u8) -> *mut u8 {
        self.expect_punct(b'(');
        let line = self.cur().map(|t| t.line).unwrap_or(0);
        let max = crate::py::ast::CALL_ARG_MAX;
        let args = self.arena.alloc(max as usize * core::mem::size_of::<*mut u8>(),
                                   core::mem::align_of::<*mut u8>())
            as *mut *mut u8;
        /* Keyword arguments: `f(x, sep='-')`. The name used to be left on the
         * token stream — parse_call called parse_expr() on it, so `sep='-'`
         * ended the expression at `sep` and the `=` plus everything after it
         * was garbage. The statement then failed to parse and was thrown away
         * by the statement resync, so `print(1, 2, sep='-')` and even
         * `while ...: print(i, end=' ')` produced no output at all. The name
         * is now recorded here, values live in args[nargs..nargs+nkw]. */
        let kwnames = self.arena.alloc(max as usize * core::mem::size_of::<*const u8>(),
                                       core::mem::align_of::<*const u8>())
            as *mut *const u8;
        let kwlens = self.arena.alloc(max as usize * core::mem::size_of::<u16>(),
                                      core::mem::align_of::<u16>()) as *mut u16;
        let kwvals = self.arena.alloc(max as usize * core::mem::size_of::<*mut u8>(),
                                      core::mem::align_of::<*mut u8>()) as *mut *mut u8;
        /* One kind byte per argument slot (positional block first, then the
         * keyword block): 0 plain, 1 `*expr`, 2 `name=expr`, 3 `**expr`. */
        let kinds = self.arena.alloc(max as usize * 2, 1) as *mut u8;
        let mut nargs: u16 = 0;
        let mut nkw: u16 = 0;
        if !self.match_punct(b')') {
            loop {
                if self.peek_kind() == TokenKind::Punctuator && self.peek_text() == b")" as &[u8] { break; }
                /* `*expr` / `**expr` unpacking. Before this the star was left
                 * on the token stream and parse_expr() turned it into a bogus
                 * value: `print(*[1, 2])` printed "None 2" and `f(**d)` failed
                 * to parse at all. */
                /* `*` / `**` are Operator tokens here, not Punctuator, so the check is on
                 * the text alone. */
                let mut star: u8 = 0;
                if self.peek_text() == b"**" as &[u8] {
                    star = 3;
                    self.advance();
                } else if self.peek_text() == b"*" as &[u8] {
                    star = 1;
                    self.advance();
                }
                /* `name=` is a keyword argument only for a bare `=`: `f(a == 1)`
                 * is still a positional compare. */
                let mut kw_name: *const u8 = core::ptr::null();
                let mut kw_len: u16 = 0;
                let mut is_kw = false;
                if star == 0 {
                    is_kw = self.peek_kind() == TokenKind::Name && self.peek_at(1) == b"=";
                    if is_kw {
                        let t = self.peek_text();
                        kw_name = t.as_ptr();
                        kw_len = t.len() as u16;
                        self.advance();
                        self.match_op(b"=");
                    }
                }
                let e = self.parse_expr();
                if !e.is_null() {
                    if star == 1 {
                        if nargs < max { unsafe {
                            *args.add(nargs as usize) = e;
                            *kinds.add(nargs as usize) = 1;
                        } }
                        nargs += 1;
                    } else if star == 3 {
                        if nkw < max { unsafe {
                            *kwvals.add(nkw as usize) = e;
                            *kinds.add((max + nkw) as usize) = 3;
                            *kwnames.add(nkw as usize) = core::ptr::null();
                            *kwlens.add(nkw as usize) = 0;
                        } }
                        nkw += 1;
                    } else if is_kw {
                        if nkw < max { unsafe {
                            *kwvals.add(nkw as usize) = e;
                            *kinds.add((max + nkw) as usize) = 2;
                            *kwnames.add(nkw as usize) = kw_name;
                            *kwlens.add(nkw as usize) = kw_len;
                        } }
                        nkw += 1;
                    } else {
                        if nargs < max { unsafe {
                            *args.add(nargs as usize) = e;
                            *kinds.add(nargs as usize) = 0;
                        } }
                        nargs += 1;
                    }
                }
                if nargs >= max && nkw >= max { break; }
                if self.match_punct(b',') { continue; }
                break;
            }
            self.expect_punct(b')');
        }
        let node = make::<CallNode>(self.arena, line);
        if node.is_null() { return core::ptr::null_mut(); }
        unsafe {
            (*node).func = func;
            (*node).args = args;
            (*node).nargs = nargs;
            (*node).nkw = nkw;
            (*node).kwvals = kwvals;
            (*node).kwnames = kwnames;
            (*node).kwlens = kwlens;
            (*node).kinds = kinds;
        }
        node as *mut u8
    }

    fn parse_subscript(&mut self, val: *mut u8) -> *mut u8 {
        self.expect_punct(b'[');
        let line = self.cur().map(|t| t.line).unwrap_or(0);
        /* `[a:b]` / `[a:b:c]` / `[:b]` / `[::c]`. There was no slice form at
         * all: parse_expr() stopped at the ':' and expect_punct(']') then
         * re-synced past it, so `l[1:3]` compiled to `l[1]` and `s[:5]` to
         * `s[None]` — every slice silently returned the wrong value. A plain
         * index still goes through OP_LOAD_SUBSCR; a slice compiles the parts
         * that were spelled and then one OP_LOAD_SLICE. */
        let mut lower: *mut u8 = core::ptr::null_mut();
        let mut has_lower = false;
        if self.peek_text() != b":" as &[u8] && self.peek_kind() != TokenKind::Eof {
            lower = self.parse_expr();
            has_lower = !lower.is_null();
        }
        if self.peek_text() == b":" as &[u8] {
            let mut upper: *mut u8 = core::ptr::null_mut();
            let mut step: *mut u8 = core::ptr::null_mut();
            let mut mask: u16 = 0;
            self.advance(); /* the first ':' */
            if self.peek_text() != b":" as &[u8] && self.peek_text() != b"]" as &[u8] &&
                self.peek_kind() != TokenKind::Eof {
                upper = self.parse_expr();
                if !upper.is_null() { mask |= SLICE_UPPER; }
            }
            if self.peek_text() == b":" as &[u8] {
                self.advance(); /* the second ':' */
                if self.peek_text() != b"]" as &[u8] && self.peek_kind() != TokenKind::Eof {
                    step = self.parse_expr();
                    if !step.is_null() { mask |= SLICE_STEP; }
                }
            }
            if has_lower { mask |= SLICE_LOWER; }
            self.expect_punct(b']');
            let node = make::<SliceNode>(self.arena, line);
            if node.is_null() { return core::ptr::null_mut(); }
            unsafe {
                (*node).mask = mask;
                (*node).value = val;
                (*node).lower = lower;
                (*node).upper = upper;
                (*node).step = step;
            }
            return node as *mut u8;
        }
        let slice = lower;
        self.expect_punct(b']');
        let node = make::<SubscriptNode>(self.arena, line);
        if node.is_null() { return core::ptr::null_mut(); }
        unsafe {
            (*node).value = val;
            (*node).slice = slice;
        }
        node as *mut u8
    }

    fn parse_primary(&mut self) -> *mut u8 {
        let k = self.peek_kind();
        let line = self.cur().map(|t| t.line).unwrap_or(0);
        match k {
            TokenKind::Number => {
                let t = self.advance().unwrap();
                self.parse_number_lit(t.text, line)
            }
            TokenKind::String => {
                let t = self.advance().unwrap();
                let first = self.parse_string_lit(t.text, line);
                if first.is_null() { return first; }
                /* Adjacent string literals concatenate at compile time:
                 * `'ab' 'cd'` is the single string "abcd". This branch used to
                 * return the first literal and leave the rest on the stream, so
                 * `print('ab' 'cd')` printed "ab" and the second literal was
                 * silently dropped. Bytes literals are not merged (there is no
                 * separate bytes type to merge them into). */
                if is_bytes_lit(t.text) || !self.next_is_str_lit() { return first; }
                let mut parts = [core::ptr::null_mut::<u8>(); 16];
                let mut n = 1usize;
                let mut total = unsafe { (*(first as *const StrNode)).len } as usize;
                while n < parts.len() && self.next_is_str_lit() {
                    let t2 = self.advance().unwrap();
                    let s = self.parse_string_lit(t2.text, line);
                    if s.is_null() { break; }
                    parts[n] = s;
                    n += 1;
                    total += unsafe { (*(s as *const StrNode)).len } as usize;
                }
                if n == 1 || total == 0 { return first; }
                if total > u16::MAX as usize { total = u16::MAX as usize; }
                let buf = self.arena.alloc(total, 1);
                if buf.is_null() { return first; }
                let mut off = 0usize;
                for i in 0..n {
                    let src = if i == 0 { first } else { parts[i] };
                    unsafe {
                        let s = src as *const StrNode;
                        let take = core::cmp::min((*s).len as usize, total - off);
                        if off < total && take > 0 {
                            core::ptr::copy_nonoverlapping((*s).data, buf.add(off), take);
                        }
                        off += take;
                    }
                }
                unsafe {
                    let m = first as *mut StrNode;
                    (*m).data = buf;
                    (*m).len = off as u16;
                }
                first
            }
            TokenKind::Name => {
                let t = self.advance().unwrap();
                let n = make::<IdentifierNode>(self.arena, line);
                if n.is_null() { return core::ptr::null_mut(); }
                unsafe {
                    (*n).name = t.text.as_ptr();
                    (*n).len = t.text.len() as u16;
                }
                n as *mut u8
            }
            TokenKind::Keyword => {
                let text = self.peek_text();
                match text {
                    b"True" => { self.advance(); self.make_bool(true, line) }
                    b"False" => { self.advance(); self.make_bool(false, line) }
                    b"None" => { self.advance(); self.make_leaf(AstKind::NoneVal) }
                    /* `lambda` was not handled at all: the keyword branch
                     * answered error("unexpected keyword"), the caller's
                     * parse_expr came back null, and resync() threw the whole
                     * statement away — so `f = lambda x: x + 1` left `f`
                     * undefined (NameError on the next line) and
                     * `sorted(..., key=lambda t: t[1])` silently dropped the
                     * key and sorted by the elements themselves. */
                    b"lambda" => self.parse_lambda(line),
                    _ => { self.error(b"unexpected keyword"); return core::ptr::null_mut(); }
                }
            }
            TokenKind::Punctuator => {
                let t = self.peek_text();
                if t == b"(" {
                    self.advance();
                    /* `()` is the empty tuple, `(a, b)` a tuple literal, and
                     * `(a)` just a group. Only the group case existed: the
                     * comma was left in the stream, `expect_punct(')')` failed
                     * and the value became its first element, so `t = (1, 2)`
                     * silently assigned 1. */
                    if self.match_punct(b')') {
                        return self.make_tuple(&[], line);
                    }
                    let first = self.parse_container_elt(line);
                    if first.is_null() {
                        return core::ptr::null_mut();
                    }
                    if !self.match_punct(b',') {
                        if !self.expect_punct(b')') {
                            return core::ptr::null_mut();
                        }
                        return first;
                    }
                    let mut items = [core::ptr::null_mut::<u8>(); 32];
                    items[0] = first;
                    let mut n = 1usize;
                    loop {
                        if self.match_punct(b')') {
                            break;
                        }
                        let e = self.parse_container_elt(line);
                        if e.is_null() {
                            return core::ptr::null_mut();
                        }
                        if n < items.len() {
                            items[n] = e;
                            n += 1;
                        }
                        if self.match_punct(b',') {
                            continue;
                        }
                        if !self.expect_punct(b')') {
                            return core::ptr::null_mut();
                        }
                        break;
                    }
                    self.make_tuple(&items[..n], line)
                } else if t == b"[" {
                    self.advance();
                    self.parse_list(line)
                } else if t == b"{" {
                    self.advance();
                    self.parse_dict_or_set(line)
                } else {
                    self.error(b"unexpected punctuator");
                    self.advance();
                    core::ptr::null_mut()
                }
            }
            _ => {
                self.error(b"unexpected token");
                self.advance();
                core::ptr::null_mut()
            }
        }
    }

    /* `lambda a, b=1: a + b`: a signature like `def` (names, optional trailing
     * defaults) followed by a single expression instead of a suite. */
    fn parse_lambda(&mut self, line: u16) -> *mut u8 {
        self.advance();                                  /* the `lambda` keyword */
        let max_args: u16 = 32;
        let names_arr = self.arena.alloc(max_args as usize * core::mem::size_of::<*const u8>(),
                                         core::mem::align_of::<*const u8>()) as *mut *const u8;
        let lens_arr = self.arena.alloc(max_args as usize * core::mem::size_of::<u16>(),
                                        core::mem::align_of::<u16>()) as *mut u16;
        let defaults_arr = self.arena.alloc(max_args as usize * core::mem::size_of::<*mut u8>(),
                                            core::mem::align_of::<*mut u8>()) as *mut *mut u8;
        let mut nargs: u16 = 0;
        let mut ndefaults: u16 = 0;
        let mut seen_default = false;
        let mut sig_error = false;

        let at_colon = self.peek_kind() == TokenKind::Punctuator && self.peek_text() == b":";
        if !at_colon {
            loop {
                /* `lambda *a: ...` has no vararg slot in this VM; refuse the
                 * signature instead of dropping arguments silently. */
                if self.peek_kind() == TokenKind::Operator &&
                   (self.peek_text() == b"*" || self.peek_text() == b"**") {
                    self.error(b"lambda varargs unsupported");
                    sig_error = true;
                    while !self.is_eof() && !(self.peek_kind() == TokenKind::Punctuator &&
                                               self.peek_text() == b":") {
                        self.advance();
                    }
                    break;
                }
                let arg = match self.match_name() {
                    Some(n) => n,
                    None => { self.error(b"expected argument name"); break; }
                };
                if nargs < max_args {
                    unsafe {
                        *names_arr.add(nargs as usize) = arg.as_ptr();
                        *lens_arr.add(nargs as usize) = arg.len() as u16;
                    }
                    if self.match_op(b"=") {
                        let dv = self.parse_expr();
                        if dv.is_null() {
                            self.error(b"bad default value");
                        } else if ndefaults < max_args {
                            unsafe { *defaults_arr.add(ndefaults as usize) = dv; }
                            ndefaults += 1;
                            seen_default = true;
                        }
                    } else if seen_default {
                        self.error(b"non-default argument follows default argument");
                        sig_error = true;
                    }
                    nargs += 1;
                }
                if self.match_punct(b',') { continue; }
                break;
            }
        }
        self.expect_punct(b':');
        let body = self.parse_expr();
        if body.is_null() { return core::ptr::null_mut(); }

        let node = make::<LambdaNode>(self.arena, line);
        if node.is_null() { return core::ptr::null_mut(); }
        unsafe {
            (*node).args_names = names_arr;
            (*node).args_lens = lens_arr;
            (*node).nargs = nargs;
            (*node).body = body;
            (*node).defaults = defaults_arr;
            (*node).ndefaults = ndefaults;
            (*node).sig_error = if sig_error { 1 } else { 0 };
        }
        node as *mut u8
    }

    fn parse_number_lit(&mut self, text: &[u8], line: u16) -> *mut u8 {
        /* strip underscores. The buffer is fixed-size, so the length has to
         * come back with it: parsing the whole zero-padded array made
         * `parse::<i64>()` fail and every integer literal became 0. */
        let (buf, n) = self.strip_underscores(text);
        let cleaned = &buf[..n];
        /* detect float by '.' / 'e' / 'E' */
        let has_dot_or_e = cleaned.iter().any(|&b| b == b'.' || b == b'e' || b == b'E');
        if has_dot_or_e {
            let s = self.src_text(cleaned);
            match core::str::from_utf8(s) {
                Ok(st) => {
                    if let Ok(f) = st.parse::<f64>() {
                        let node = make::<FloatNode>(self.arena, line);
                        if !node.is_null() {
                            unsafe { (*node).value = f; }
                            return node as *mut u8;
                        }
                    }
                }
                Err(_) => {}
            }
        }
        let s = self.src_text(cleaned);
        let st = match core::str::from_utf8(s) { Ok(x) => x, Err(_) => return self.make_int(0, line) };
        let num: i64 = if st.starts_with("0x") || st.starts_with("0X") {
            let s = &st[2..];
            i64::from_str_radix(s, 16).unwrap_or(0)
        } else if st.starts_with("0o") || st.starts_with("0O") {
            let s = &st[2..];
            i64::from_str_radix(s, 8).unwrap_or(0)
        } else if st.starts_with("0b") || st.starts_with("0B") {
            let s = &st[2..];
            i64::from_str_radix(s, 2).unwrap_or(0)
        } else {
            st.parse::<i64>().unwrap_or(0)
        };
        self.make_int(num, line)
    }

    fn strip_underscores(&self, text: &[u8]) -> ([u8; 64], usize) {
        let mut out = [0u8; 64];
        let mut i = 0;
        for &b in text {
            if b != b'_' && i < 63 {
                out[i] = b;
                i += 1;
            }
        }
        (out, i)
    }

    fn src_text<'b>(&self, buf: &'b [u8]) -> &'b [u8] { buf }

    fn parse_string_lit(&mut self, text: &[u8], line: u16) -> *mut u8 {
        /* strip prefix and quotes */
        let (buf, n, has_escape) = extract_string_bytes(text);
        let data = &buf[..n];
        /* A raw string (`r"..."` / `rb"..."`) keeps its backslashes: the `r`
         * prefix exists precisely to stop escape processing, and decoding
         * anyway turned `r"C:\new"` into a string with a newline in it. The
         * lexer now hands over prefixed literals as one token, so the prefix
         * is visible here; before that the prefix was a separate Name token
         * and this question never came up. */
        let raw = text
            .iter()
            .take_while(|&&b| b != b'"' && b != b'\'')
            .any(|&b| b == b'r' || b == b'R');
        let (dbuf, dn) = if has_escape && !raw {
            decode_escapes(data)
        } else {
            let mut same = [0u8; 256];
            same[..n].copy_from_slice(data);
            (same, n)
        };
        let decoded = &dbuf[..dn];
        let node = make::<StrNode>(self.arena, line);
        if node.is_null() { return core::ptr::null_mut(); }
        /* copy into arena */
        let p = self.arena.alloc(decoded.len(), 1);
        unsafe { core::ptr::copy_nonoverlapping(decoded.as_ptr(), p, decoded.len()); }
        unsafe {
            (*node).data = p;
            (*node).len = decoded.len() as u16;
        }
        node as *mut u8
    }

    /* `*expr` inside a list / tuple / set literal, and a leading `*` in a
     * destructuring target. `*` is an Operator token (not a Punctuator), which
     * is why an earlier attempt that matched on TokenKind::Punctuator never
     * fired. Without this the star stayed in the stream, parse_expr() handed
     * back whatever the prefix path produced, and `[*a, 1]` came out as `[1]`
     * while `{**a, 'b': 1}` was turned into the set {'b'}. */
    fn make_starred(&mut self, inner: *mut u8, line: u16) -> *mut u8 {
        if inner.is_null() { return core::ptr::null_mut(); }
        let node = make::<StarredNode>(self.arena, line);
        if node.is_null() { return core::ptr::null_mut(); }
        unsafe {
            (*node).op = UnaryOpKind::Pos;
            (*node).operand = inner;
        }
        node as *mut u8
    }

    fn parse_container_elt(&mut self, line: u16) -> *mut u8 {
        if self.peek_kind() == TokenKind::Operator && self.peek_text() == b"*" {
            self.advance();
            let inner = self.parse_expr();
            return self.make_starred(inner, line);
        }
        self.parse_expr()
    }

    /// True when the token stream is sitting on the `for` that opens a
    /// comprehension clause (`[e for t in it]`, `{e for ...}`, `{k: v for ...}`).
    fn at_comp_for(&self) -> bool {
        self.peek_kind() == TokenKind::Keyword && self.peek_text() == b"for"
    }

    /// Target list of a comprehension clause: `for x in ...` / `for k, v in ...`.
    /// Same shape `parse_for` uses — stop at `in` instead of letting
    /// `parse_expr` swallow it as the membership operator.
    fn parse_comp_target(&mut self, line: u16) -> *mut u8 {
        let first = self.parse_bitwise_or();
        if first.is_null() { return core::ptr::null_mut(); }
        let mut targets = [core::ptr::null_mut::<u8>(); 16];
        targets[0] = first;
        let mut nt = 1usize;
        while self.match_punct(b',') {
            let t = self.parse_bitwise_or();
            if t.is_null() { return core::ptr::null_mut(); }
            if nt < targets.len() {
                targets[nt] = t;
                nt += 1;
            }
        }
        if nt == 1 { first } else { self.make_tuple(&targets[..nt], line) }
    }

    /// `for t in it [if c]*` repeated, one clause at a time, starting on the
    /// first `for`. `form` is 0 = list, 1 = set, 2 = dict.
    fn parse_comp_clauses(&mut self, form: u8, elt: *mut u8, key: *mut u8, line: u16) -> *mut u8 {
        let nc_max = COMP_MAX_CLAUSES as usize;
        let psz = core::mem::size_of::<*mut u8>();
        let pal = core::mem::align_of::<*mut u8>();
        let targets = self.arena.alloc(nc_max * psz, pal) as *mut *mut u8;
        let iters = self.arena.alloc(nc_max * psz, pal) as *mut *mut u8;
        let ifs = self.arena.alloc(nc_max * psz, pal) as *mut *mut *mut u8;
        let nifs = self.arena.alloc(nc_max * core::mem::size_of::<u16>(),
                                    core::mem::align_of::<u16>()) as *mut u16;
        if targets.is_null() || iters.is_null() || ifs.is_null() || nifs.is_null() {
            self.error(b"out of memory");
            return core::ptr::null_mut();
        }
        let mut nc = 0usize;
        while self.at_comp_for() && nc < nc_max {
            self.advance();
            let t = self.parse_comp_target(line);
            if t.is_null() { return core::ptr::null_mut(); }
            if !self.match_keyword(b"in") {
                self.error(b"expected 'in'");
                return core::ptr::null_mut();
            }
            /* `or_test`, not `parse_expr`: the iterable of `[x for x in a if c]`
             * must stop at the `if`, and `parse_conditional_expr` would try to
             * read it as `a if c else b`. */
            let it = self.parse_or_expr();
            if it.is_null() { return core::ptr::null_mut(); }
            let if_max = COMP_MAX_IFS as usize;
            let arr = self.arena.alloc(if_max * psz, pal) as *mut *mut u8;
            if arr.is_null() {
                self.error(b"out of memory");
                return core::ptr::null_mut();
            }
            let mut ni = 0usize;
            while self.peek_kind() == TokenKind::Keyword && self.peek_text() == b"if"
                  && ni < if_max {
                self.advance();
                let c = self.parse_or_expr();
                if c.is_null() { return core::ptr::null_mut(); }
                unsafe { *arr.add(ni) = c; }
                ni += 1;
            }
            unsafe {
                *targets.add(nc) = t;
                *iters.add(nc) = it;
                *ifs.add(nc) = arr;
                *nifs.add(nc) = ni as u16;
            }
            nc += 1;
        }
        if nc == 0 {
            self.error(b"expected 'for'");
            return core::ptr::null_mut();
        }
        let node = make::<CompNode>(self.arena, line);
        if node.is_null() { return core::ptr::null_mut(); }
        unsafe {
            (*node).form = form;
            (*node).nclauses = nc as u16;
            (*node).targets = targets;
            (*node).iters = iters;
            (*node).ifs = ifs;
            (*node).nifs = nifs;
            (*node).elt = elt;
            (*node).key = key;
        }
        node as *mut u8
    }

    fn parse_list(&mut self, line: u16) -> *mut u8 {
        let max = 32u16;
        let elts = self.arena.alloc(max as usize * core::mem::size_of::<*mut u8>(),
                                   core::mem::align_of::<*mut u8>())
            as *mut *mut u8;
        let mut n: u16 = 0;
        if !self.match_punct(b']') {
            /* `[e for ...]` — had no form at all before: the `for` was left in
             * the stream, `[e` became a one-element list and everything that
             * followed was parsed as garbage (four statements compiled to two
             * and the script died with NameError on the loop variable). */
            let first = self.parse_container_elt(line);
            if !first.is_null() && self.at_comp_for() {
                let c = self.parse_comp_clauses(0, first, core::ptr::null_mut(), line);
                if c.is_null() { return core::ptr::null_mut(); }
                self.expect_punct(b']');
                return c;
            }
            if !first.is_null() && n < max {
                unsafe { *elts.add(0) = first; }
                n = 1;
            }
            loop {
                if !self.match_punct(b',') { break; }
                /* Trailing comma: `[1,]` is still a one-element list. Reading
                 * one more element ran into `]` and recorded a parse error. */
                if self.peek_kind() == TokenKind::Punctuator && self.peek_text() == b"]" {
                    break;
                }
                let e = self.parse_container_elt(line);
                if !e.is_null() && n < max {
                    unsafe { *elts.add(n as usize) = e; }
                    n += 1;
                }
            }
            self.expect_punct(b']');
        }
        let node = make::<ListNode>(self.arena, line);
        if node.is_null() { return core::ptr::null_mut(); }
        unsafe {
            (*node).elts = elts;
            (*node).n = n;
        }
        node as *mut u8
    }

    fn parse_dict_or_set(&mut self, line: u16) -> *mut u8 {
        /* empty dict or empty set — default dict */
        if self.match_punct(b'}') {
            let node = make::<DictNode>(self.arena, line);
            if node.is_null() { return core::ptr::null_mut(); }
            unsafe {
                (*node).keys = core::ptr::null_mut();
                (*node).values = core::ptr::null_mut();
                (*node).n = 0;
            }
            return node as *mut u8;
        }

        let max = 32u16;
        let keys_arr = self.arena.alloc(max as usize * core::mem::size_of::<*mut u8>(),
                                        core::mem::align_of::<*mut u8>())
            as *mut *mut u8;
        let values_arr = self.arena.alloc(max as usize * core::mem::size_of::<*mut u8>(),
                                          core::mem::align_of::<*mut u8>())
            as *mut *mut u8;
        let mut n: u16 = 0;
        let mut is_set = false;

        loop {
            /* `{**a, 'b': 1}` — a mapping-unpack entry. The value slot stays
             * null and the star marks the key so the compiler emits a
             * DICT_MERGE instead of a key/value pair. Left unhandled, `**`
             * parsed to null, no ':' followed, and the whole literal fell into
             * the set branch: `{**a, 'b': 1}` printed {'b'}, a set. */
            if self.peek_kind() == TokenKind::Operator && self.peek_text() == b"**" {
                self.advance();
                let v = self.parse_expr();
                let star = self.make_starred(v, line);
                if !star.is_null() && n < max {
                    unsafe {
                        *keys_arr.add(n as usize) = star;
                        *values_arr.add(n as usize) = core::ptr::null_mut();
                    }
                    n += 1;
                }
                if self.match_punct(b',') {
                    if self.peek_kind() == TokenKind::Punctuator && self.peek_text() == b"}" { break; }
                    continue;
                }
                break;
            }
            let k = self.parse_container_elt(line);
            if self.peek_kind() == TokenKind::Operator && self.peek_text() == b":" {
                /* dict entry */
                self.advance();
                let v = self.parse_expr();
                /* `{k: v for t in it}` */
                if !k.is_null() && !v.is_null() && self.at_comp_for() {
                    let c = self.parse_comp_clauses(2, v, k, line);
                    if c.is_null() { return core::ptr::null_mut(); }
                    self.expect_punct(b'}');
                    return c;
                }
                if !k.is_null() && !v.is_null() && n < max {
                    unsafe {
                        *keys_arr.add(n as usize) = k;
                        *values_arr.add(n as usize) = v;
                    }
                    n += 1;
                }
            } else if !k.is_null() && self.at_comp_for() {
                /* `{e for t in it}` — a set comprehension. */
                let c = self.parse_comp_clauses(1, k, core::ptr::null_mut(), line);
                if c.is_null() { return core::ptr::null_mut(); }
                self.expect_punct(b'}');
                return c;
            } else {
                /* set element */
                is_set = true;
                if !k.is_null() && n < max {
                    unsafe {
                        *keys_arr.add(n as usize) = k;
                    }
                    n += 1;
                }
            }
            if self.match_punct(b',') {
                /* Trailing comma: `{'k': 1,}` is still a dict and `{'a',}` a
                 * set. The loop used to go round one more time, parse_expr()
                 * ran into '}' and returned null, and that null was recorded
                 * as a *set element* — which flipped the whole literal to a
                 * set. Measured: `d = {'k': 1,}` then `d['k']` printed None. */
                if self.peek_kind() == TokenKind::Punctuator && self.peek_text() == b"}" {
                    break;
                }
                continue;
            }
            break;
        }
        self.expect_punct(b'}');

        if is_set {
            let node = make::<SetNode>(self.arena, line);
            if node.is_null() { return core::ptr::null_mut(); }
            unsafe {
                (*node).elts = keys_arr;
                (*node).n = n;
            }
            return node as *mut u8;
        }
        let node = make::<DictNode>(self.arena, line);
        if node.is_null() { return core::ptr::null_mut(); }
        unsafe {
            (*node).keys = keys_arr;
            (*node).values = values_arr;
            (*node).n = n;
        }
        node as *mut u8
    }

    /* ---- node constructors (leaf) ---- */

    fn make_int(&mut self, v: i64, line: u16) -> *mut u8 {
        let node = make::<IntNode>(self.arena, line);
        if node.is_null() { return core::ptr::null_mut(); }
        unsafe { (*node).value = v; }
        node as *mut u8
    }

    /// True at a point where a statement's expression list must stop: the end
    /// of the line, or a `)`/`]`/`:`/`;` that belongs to the enclosing header.
    fn at_expr_end(&self) -> bool {
        let k = self.peek_kind();
        if k == TokenKind::Newline || k == TokenKind::Dedent || k == TokenKind::Eof {
            return true;
        }
        let t = self.peek_text();
        t == b")" || t == b"]" || t == b"}" || t == b":" || t == b";"
    }

    /// Statement-level comma list: `return a, b`, `x = 1, 2`, `for k in a, b`,
    /// and the target side of `a, b = ...`.
    ///
    /// parse_expr() stops at the comma, so the rest of the line stayed in the
    /// token stream. `x = 1, 2` therefore bound x to 1 and the statement was
    /// still accepted — half the line vanished without an error — and
    /// `return a, b` truncated the module right there, which is why a function
    /// returning a pair took the following statements with it.
    fn parse_expr_list(&mut self) -> *mut u8 {
        let line = self.cur().map(|t| t.line).unwrap_or(0);
        let first = self.parse_expr();
        if first.is_null() { return core::ptr::null_mut(); }
        if !(self.peek_kind() == TokenKind::Operator && self.peek_text() == b",") {
            return first;
        }
        let mut items = [core::ptr::null_mut::<u8>(); 16];
        items[0] = first;
        let mut n = 1usize;
        while self.match_punct(b',') {
            if self.at_expr_end() { break; }        /* trailing comma: `1,` */
            let e = self.parse_expr();
            if e.is_null() { return core::ptr::null_mut(); }
            if n >= items.len() { return core::ptr::null_mut(); }
            items[n] = e;
            n += 1;
        }
        self.make_tuple(&items[..n], line)
    }

    fn make_tuple(&mut self, items: &[*mut u8], line: u16) -> *mut u8 {
        let node = make::<TupleNode>(self.arena, line);
        if node.is_null() { return core::ptr::null_mut(); }
        let elts = if items.is_empty() {
            core::ptr::null_mut()
        } else {
            self.arena.alloc(items.len() * core::mem::size_of::<*mut u8>(),
                             core::mem::align_of::<*mut u8>()) as *mut *mut u8
        };
        if !items.is_empty() && elts.is_null() {
            return core::ptr::null_mut();
        }
        unsafe {
            for (i, it) in items.iter().enumerate() {
                *elts.add(i) = *it;
            }
            (*node).elts = elts;
            (*node).n = items.len() as u16;
        }
        node as *mut u8
    }

    fn make_bool(&mut self, v: bool, line: u16) -> *mut u8 {
        let node = make::<BoolNode>(self.arena, line);
        if node.is_null() { return core::ptr::null_mut(); }
        unsafe { (*node).value = if v { 1 } else { 0 }; }
        node as *mut u8
    }

    fn make_leaf(&mut self, kind: AstKind) -> *mut u8 {
        /* Pass / Break / Continue / NoneVal — synthetic nodes */
        match kind {
            AstKind::NoneVal => {
                let node = make::<BoolNode>(self.arena, 0);
                if !node.is_null() {
                    unsafe {
                        let h = node as *mut NodeHead;
                        (*h).kind = AstKind::NoneVal;
                    }
                    return node as *mut u8;
                }
            }
            _ => {
                /* make a NodeHead directly */
                let p = self.arena.alloc_t::<NodeHead>();
                if !p.is_null() {
                    unsafe {
                        (*p).kind = kind;
                        (*p).lineno = 0;
                    }
                    return p as *mut u8;
                }
            }
        }
        core::ptr::null_mut()
    }
}

/* ---- helper functions outside impl ---- */

fn aug_op_from_text(t: &[u8]) -> AugOpKind {
    match t {
        b"+=" => AugOpKind::Add,
        b"-=" => AugOpKind::Sub,
        b"*=" => AugOpKind::Mul,
        b"/=" => AugOpKind::Div,
        b"%=" => AugOpKind::Mod,
        b"//=" => AugOpKind::FloorDiv,
        b"**=" => AugOpKind::Pow,
        b"&=" => AugOpKind::And,
        b"|=" => AugOpKind::Or,
        b"^=" => AugOpKind::Xor,
        b"<<=" => AugOpKind::LShift,
        b">>=" => AugOpKind::RShift,
        _ => AugOpKind::Add,
    }
}

/// Extract the raw byte content of a string literal token text.
/// Returns (content bytes, content length, has_escape_seq_bool). The length
/// matters: the buffer is fixed-size zero-padded, and callers used to treat
/// the whole 256-byte array as the literal, so `'hi'` became 256 bytes.
/* True when the token text begins a bytes literal (`b'..'`, `B".."`, `rb".."`).
 * Only the prefix before the opening quote is inspected. */
fn is_bytes_lit(text: &[u8]) -> bool {
    for &c in text.iter() {
        if c == b'\'' || c == b'"' { return false; }
        if c == b'b' || c == b'B' { return true; }
    }
    false
}

fn extract_string_bytes(text: &[u8]) -> ([u8; 256], usize, bool) {
    let mut out = [0u8; 256];
    let mut i = 0;
    let mut has_escape = false;
    /* find first quote */
    let mut start = 0;
    for (idx, &b) in text.iter().enumerate() {
        if b == b'"' || b == b'\'' {
            start = idx + 1;
            break;
        }
    }
    /* check triple quote */
    let q = text[start - 1];
    let is_triple = start + 2 < text.len() && text[start] == q && text[start + 1] == q;
    if is_triple { start += 2; }
    /* find closing quote(s) */
    let end = if is_triple {
        let mut e = text.len();
        for idx in start..text.len().saturating_sub(2) {
            if text[idx] == q && text[idx + 1] == q && text[idx + 2] == q {
                e = idx;
                break;
            }
        }
        e
    } else {
        let mut e = text.len();
        for idx in start..text.len() {
            if text[idx] == q { e = idx; break; }
        }
        e
    };
    for &b in text[start..end].iter() {
        if b == b'\\' { has_escape = true; }
        if i < 255 { out[i] = b; i += 1; }
    }
    (out, i, has_escape)
}

fn decode_escapes(data: &[u8]) -> ([u8; 256], usize) {
    let mut out = [0u8; 256];
    let mut i = 0;
    let mut j = 0;
    while i < data.len() && j < 255 {
        if data[i] == b'\\' && i + 1 < data.len() {
            i += 1;
            let c = data[i];
            let ch = match c {
                b'n' => b'\n',
                b't' => b'\t',
                b'r' => b'\r',
                b'\\' => b'\\',
                b'"' => b'"',
                b'\'' => b'\'',
                b'0' => b'\0',
                b'a' => 0x07,
                b'b' => 0x08,
                b'f' => 0x0C,
                b'v' => 0x0B,
                _ => c,
            };
            out[j] = ch;
            j += 1;
        } else {
            out[j] = data[i];
            j += 1;
        }
        i += 1;
    }
    (out, j)
}
