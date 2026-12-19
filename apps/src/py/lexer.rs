//! nus-python - lexical analyser.
//!
//! Scans UTF-8 source bytes into a flat token array (arena-allocated,
//! static 4096-token cap). Handles Python 3 indent-sensitive line structure,
//! triple-quoted strings, all number bases with underscore separators, and
//! the full keyword table. String prefixes `b` / `r` / `rb` / `br` (either
//! case) are part of the token, so the parser can tell a bytes literal and a
//! raw string from a plain one. F-strings are not interpolated and not
//! accepted: `f"..."` lexes as Name("f") + String, which the parser rejects
//! with a syntax error rather than printing the braces literally. `match`
//! statements are SyntaxError too (the parser rejects them).
//!
//! The lexer itself does not allocate from the arena — tokens are stacked
//! into a fixed `Token [4096]` array owned by the caller. This matches how
//! the C-side `arena.c` hands the parser tokens, so the VM and the compiler
//! can never disagree about token positions.

#![allow(dead_code)]

pub const MAX_TOKENS: usize = 4096;
pub const MAX_INDENT: usize = 64;

/// Keyword bytes, sorted for linear scan (short table).
const KEYWORDS: &[&[u8]] = &[
    b"False", b"None", b"True",
    b"and", b"as", b"assert",
    b"async", b"await",
    b"break",
    b"class", b"continue",
    b"def", b"del",
    b"elif", b"else", b"except",
    b"finally", b"for", b"from",
    b"global",
    b"if", b"import", b"in", b"is",
    b"lambda", b"nonlocal", b"not",
    b"or",
    b"pass", b"raise", b"return",
    b"try",
    b"while", b"with",
    b"yield",
];

#[repr(u8)]
#[derive(Clone, Copy, PartialEq, Eq)]
pub enum TokenKind {
    Name,
    Number,
    String,
    Operator,
    Punctuator,
    Keyword,
    Indent,
    Dedent,
    Newline,
    Eof,
    Error,
}

#[repr(C)]
#[derive(Clone, Copy)]
pub struct Token<'a> {
    pub kind: TokenKind,
    pub line: u16,
    pub start: u16,   /* byte offset in source */
    pub len: u16,     /* byte length of text */
    pub text: &'a [u8],  /* borrowed slice into source */
}

/* ---- operator table (longest-match first) ---- */
const OPS: &[&[u8]] = &[
    b"++", b"--", b"**", b"//", b"<<=", b">>=",
    b"+=", b"-=", b"*=", b"/=", b"%=", b"//=", b"**=",
    b"&=", b"|=", b"^=", b"<<=", b">>=",
    b":=", b"->", b"...",
    b"==", b"!=", b"<=", b">=", b"<-",
    b"+", b"-", b"*", b"/", b"%", b"//", b"**",
    b"<<", b">>", b"&", b"|", b"^", b"~",
    b"<", b">", b"=", b"!",
    b":", b";", b",", b".", b"@",
];

/* ---- punctuators ---- */
const PUNCTS: &[u8] = b"()[]{}";

/* ------------------------------------------------------------------------- */

pub struct Lexer<'a> {
    src: &'a [u8],
    pos: usize,
    line: u16,
    col: u16,
    indent_stack: [u16; MAX_INDENT],
    indent_top: u16,   /* current stack top (number of dedents pending) */
    pending_dedents: u16,
    tokens: &'a mut [Token<'a>],
    count: usize,
    at_line_start: bool,
    had_indent_token: bool,  /* Indent/Dedent emitted on this logical line */
    /* Nesting depth of ( [ { . Newlines inside brackets are not logical line
     * ends in Python, so neither a Newline token nor an indent change may be
     * produced there. Without this, `print('a'\n      'b')` ended the call at
     * the newline and the continuation was parsed as a new statement. */
    bracket_depth: u16,
}

impl<'a> Lexer<'a> {
    pub fn new(src: &'a [u8], tokens: &'a mut [Token<'a>]) -> Lexer<'a> {
        Lexer {
            src,
            pos: 0,
            line: 1,
            col: 0,
            indent_stack: [0u16; MAX_INDENT],
            indent_top: 0,
            pending_dedents: 0,
            tokens,
            count: 0,
            at_line_start: true,
            had_indent_token: false,
            bracket_depth: 0,
        }
    }

    pub fn count(&self) -> usize {
        self.count
    }

    pub fn token_ptr(&self) -> *const Token<'a> {
        self.tokens.as_ptr()
    }

    pub fn run(&mut self) -> usize {
        /* Push base indent 0 */
        self.indent_stack[0] = 0;
        self.indent_top = 0;

        while self.pos < self.src.len() {
            if self.count >= MAX_TOKENS {
                self.emit(TokenKind::Error, self.line, self.pos, 0);
                break;
            }
            let c = self.src[self.pos];
            if c == b'\n' {
                if self.bracket_depth > 0 {
                    /* physical newline inside ( [ { — not a logical line end */
                    self.advance();
                    continue;
                }
                self.handle_newline();
                continue;
            }
            if self.at_line_start {
                if self.bracket_depth > 0 {
                    /* continuation line: indentation is plain whitespace */
                    self.at_line_start = false;
                } else {
                    self.handle_indent();
                    /* If we hit EOF at indent time, stop */
                    if self.pos >= self.src.len() {
                        break;
                    }
                    if self.count >= MAX_TOKENS {
                        self.emit(TokenKind::Error, self.line, self.pos, 0);
                        break;
                    }
                    if self.src[self.pos] == b'\n' {
                        /* blank line: skip */
                        continue;
                    }
                }
            }
            self.next_token();
        }

        /* Emit remaining dedents */
        while self.indent_top > 0 {
            if self.count >= MAX_TOKENS { break; }
            self.emit(TokenKind::Dedent, self.line, self.pos, 0);
            self.indent_top -= 1;
        }
        /* EOF */
        if self.count < MAX_TOKENS {
            self.emit(TokenKind::Eof, self.line, self.pos, 0);
        }
        self.count
    }

    fn peek(&self, off: usize) -> u8 {
        let p = self.pos + off;
        if p < self.src.len() { self.src[p] } else { 0 }
    }

    fn advance(&mut self) {
        if self.pos < self.src.len() {
            if self.src[self.pos] == b'\n' {
                self.line += 1;
                self.col = 0;
            } else {
                self.col += 1;
            }
            self.pos += 1;
        }
    }

    fn skip(&mut self, n: usize) {
        for _ in 0..n { self.advance(); }
    }

    fn emit(&mut self, kind: TokenKind, line: u16, start: usize, len: usize) {
        if self.count >= MAX_TOKENS { return; }
        let end = start + len;
        let slice = if end <= self.src.len() {
            &self.src[start..end]
        } else {
            &self.src[start..self.src.len()]
        };
        self.tokens[self.count] = Token {
            kind,
            line,
            start: start as u16,
            len: len as u16,
            text: slice,
        };
        self.count += 1;
    }

    /* ---- newline handling ---- */
    fn handle_newline(&mut self) {
        let before = self.pos;
        self.advance();
        if self.had_indent_token {
            /* Only emit a real Newline if we saw some tokens on this logical line */
            self.emit(TokenKind::Newline, self.line.saturating_sub(1), before, 1);
        }
        self.at_line_start = true;
        self.had_indent_token = false;
    }

    /* ---- indent / dedent ---- */
    fn handle_indent(&mut self) {
        let mut indent: u16 = 0;
        loop {
            let c = self.peek(0);
            if c == b' ' { indent += 1; self.advance(); }
            else if c == b'\t' {
                /* Python: expand tab to next multiple of 8 */
                indent = (indent + 8) & !7;
                self.advance();
            } else if c == b'\n' || c == 0 {
                /* blank line or EOF — skip to next real line */
                self.skip_to_eol();
                if self.pos >= self.src.len() { return; }
                indent = 0;
                continue;
            } else if c == b'#' {
                /* comment-only line — skip */
                self.skip_to_eol();
                self.at_line_start = true;
                return;
            } else {
                break;
            }
        }
        self.at_line_start = false;
        self.had_indent_token = true;

        let top = self.indent_stack[self.indent_top as usize];
        if indent > top {
            /* new indent level */
            if (self.indent_top as usize) + 1 >= MAX_INDENT {
                /* too deep — treat as error */
                self.emit(TokenKind::Error, self.line, self.pos, 0);
                return;
            }
            self.indent_top += 1;
            self.indent_stack[self.indent_top as usize] = indent;
            self.emit(TokenKind::Indent, self.line, self.pos, 0);
        } else if indent < top {
            /* dedent */
            loop {
                if self.indent_top == 0 { break; }
                self.indent_top -= 1;
                let new_top = self.indent_stack[self.indent_top as usize];
                self.emit(TokenKind::Dedent, self.line, self.pos, 0);
                if indent >= new_top { break; }
            }
            /* if indent != new_top, we have inconsistent indentation */
        }
        /* if indent == top: do nothing */
    }

    fn skip_to_eol(&mut self) {
        while self.pos < self.src.len() && self.src[self.pos] != b'\n' {
            self.advance();
        }
        if self.pos < self.src.len() && self.src[self.pos] == b'\n' {
            self.advance();
        }
    }

    /* ---- one token ---- */
    fn next_token(&mut self) {
        let start = self.pos;
        let line = self.line;
        let c = self.src[self.pos];

        /* skip whitespace */
        if c == b' ' || c == b'\t' || c == b'\r' {
            self.advance();
            return;
        }
        /* comment */
        if c == b'#' {
            self.skip_to_eol();
            return;
        }

        /* String prefixes come before identifiers: `b"x"` is a bytes literal,
         * `r"\n"` a raw string, `rb"x"` both. This block used to sit *after*
         * the identifier branch below, so it was unreachable for every prefix
         * that starts with a letter - which is all of them: `b"hi"` lexed as
         * Name("b") + String("his"), and the parser's is_bytes_lit() and the
         * whole prefix path in scan_string() could never fire. A quote must
         * follow the prefix, otherwise `rblock` / `bring` would start a string
         * that swallowed the rest of the line. */
        {
            let q1 = self.peek(1);
            let q2 = self.peek(2);
            let quote = |b: u8| b == b'"' || b == b'\'';
            if quote(q1) && (c == b'b' || c == b'B' || c == b'r' || c == b'R') {
                self.scan_string(start, line, 1);
                return;
            }
            if quote(q2)
                && (((c == b'r' || c == b'R') && (q1 == b'b' || q1 == b'B'))
                    || ((c == b'b' || c == b'B') && (q1 == b'r' || q1 == b'R')))
            {
                self.scan_string(start, line, 2);
                return;
            }
        }

        /* identifier or keyword — also catches async/await as keywords */
        if is_ident_start(c) {
            self.scan_ident_or_keyword(start, line);
            return;
        }

        /* number */
        if is_digit(c) {
            self.scan_number(start, line);
            return;
        }

        /* string without a prefix — the prefixed forms were handled above */
        if c == b'"' || c == b'\'' {
            self.scan_string(start, line, 0);
            return;
        }

        /* punctuator */
        if PUNCTS.contains(&c) {
            self.advance();
            /* Track bracket nesting: newlines inside ( [ { are not logical
             * line ends, so the lexer must not emit Newline/Indent/Dedent
             * while a bracket is open. */
            match c {
                b'(' | b'[' | b'{' => {
                    if self.bracket_depth < u16::MAX { self.bracket_depth += 1; }
                }
                b')' | b']' | b'}' => {
                    if self.bracket_depth > 0 { self.bracket_depth -= 1; }
                }
                _ => {}
            }
            self.emit(TokenKind::Punctuator, line, start, 1);
            return;
        }

        /* operator — longest match */
        if let Some(op_len) = self.match_op() {
            self.skip(op_len);
            self.emit(TokenKind::Operator, line, start, op_len);
            return;
        }

        /* unknown char */
        self.advance();
        self.emit(TokenKind::Error, line, start, 1);
    }

    fn scan_ident_or_keyword(&mut self, start: usize, line: u16) {
        while self.pos < self.src.len() && is_ident_cont(self.src[self.pos]) {
            self.advance();
        }
        let len = self.pos - start;
        let text = &self.src[start..start + len];
        if is_keyword(text) {
            self.emit(TokenKind::Keyword, line, start, len);
        } else {
            self.emit(TokenKind::Name, line, start, len);
        }
    }

    fn scan_number(&mut self, start: usize, line: u16) {
        /* decide base */
        let c = self.src[self.pos];
        let c2 = self.peek(1);
        let mut base: u32 = 10;
        let mut skip2 = false;
        if c == b'0' {
            if c2 == b'x' || c2 == b'X' { base = 16; skip2 = true; }
            else if c2 == b'o' || c2 == b'O' { base = 8; skip2 = true; }
            else if c2 == b'b' || c2 == b'B' { base = 2; skip2 = true; }
        }
        if skip2 { self.skip(2); }

        loop {
            let c = self.peek(0);
            if c == b'_' { self.advance(); continue; }
            if base == 16 && is_hex_digit(c) { self.advance(); continue; }
            if base == 8 && is_oct_digit(c) { self.advance(); continue; }
            if base == 2 && (c == b'0' || c == b'1') { self.advance(); continue; }
            if base == 10 && is_digit(c) { self.advance(); continue; }
            /* floating point part — only for base 10 */
            if base == 10 && c == b'.' {
                self.advance();
                continue;
            }
            if base == 10 && (c == b'e' || c == b'E') {
                self.advance();
                let n = self.peek(0);
                if n == b'+' || n == b'-' { self.advance(); }
                continue;
            }
            break;
        }
        let len = self.pos - start;
        self.emit(TokenKind::Number, line, start, len);
    }

    fn scan_string(&mut self, start: usize, line: u16, prefix_len: usize) {
        self.skip(prefix_len);
        let q = self.src[self.pos];
        self.advance();

        /* triple quote? */
        let triple = self.peek(0) == q && self.peek(1) == q;
        if triple { self.skip(2); }

        /* collect bytes; handle escape sequences lightly — accept raw */
        loop {
            let c = self.peek(0);
            if c == 0 { break; }
            if c == b'\\' { self.advance(); if self.peek(0) != 0 { self.advance(); } continue; }
            if triple {
                if c == q && self.peek(1) == q && self.peek(2) == q {
                    self.skip(3);
                    break;
                }
                self.advance();
            } else {
                if c == q { self.advance(); break; }
                if c == b'\n' { break; /* unterminated single-line string */ }
                self.advance();
            }
        }
        let end = self.pos;
        self.emit(TokenKind::String, line, start, end - start);
    }

    /// Longest matching operator at the current position.
    ///
    /// The table below is hand-ordered and used to be scanned first-match, so a
    /// three-character operator whose two-character prefix sat earlier in the
    /// table never matched: `a //= 2` lexed as `//` + `=` and `a **= 3` as
    /// `**` + `=`, which the parser then rejected. Scanning for the *longest*
    /// match makes the table's order irrelevant.
    fn match_op(&mut self) -> Option<usize> {
        let mut best = 0usize;
        for op in OPS.iter() {
            if op.len() > best && self.src[self.pos..].starts_with(op) {
                best = op.len();
            }
        }
        if best > 0 { Some(best) } else { None }
    }
}

/* ---- helpers ---- */

#[inline]
fn is_ident_start(c: u8) -> bool {
    c == b'_' || (c >= b'a' && c <= b'z') || (c >= b'A' && c <= b'Z')
}

#[inline]
fn is_ident_cont(c: u8) -> bool {
    is_ident_start(c) || is_digit(c)
}

#[inline]
fn is_digit(c: u8) -> bool {
    c >= b'0' && c <= b'9'
}

#[inline]
fn is_hex_digit(c: u8) -> bool {
    is_digit(c) || (c >= b'a' && c <= b'f') || (c >= b'A' && c <= b'F')
}

#[inline]
fn is_oct_digit(c: u8) -> bool {
    c >= b'0' && c <= b'7'
}

fn is_keyword(text: &[u8]) -> bool {
    for kw in KEYWORDS {
        if *kw == text { return true; }
    }
    false
}
