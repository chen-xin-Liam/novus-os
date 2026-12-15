//! nus-python - AST → bytecode compiler.
//!
//! Lowers the typed AST produced by [`parser`] to flat bytecode consumed
//! by the C-side VM. Output format (matches py.h):
//!
//! ```text
//!     [opcode: u8][arg: u16 little-endian]...
//! ```
//!
//! Each "code object" (module, function body) is also flattened: a header
//! followed by bytecode bytes and then three tables — consts, names,
//! varnames — all owned by the caller's arena. The compiler owns no heap
//! state beyond the arena it is given.

#![allow(dead_code)]

use crate::py::arena::Arena;
use crate::py::ast::*;
use crate::py::bc::*;

/* -------------------------------------------------------------------------
 * Fixed-capacity compiler state — no Vec, no HashMap
 * ------------------------------------------------------------------------- */

const MAX_CODE_BYTES: usize = 32_768;
const MAX_NAMES: usize = 256;
const MAX_CONSTS: usize = 256;
const MAX_VARNAMES: usize = 256;
const MAX_JUMPS: usize = 128;
const MAX_LOOPS: usize = 16;
const MAX_LOOP_JUMPS: usize = 32;
/// Must match PY_BLOCK_DEPTH in py.h: one entry per live `try` block.
const MAX_BLOCKS: usize = 8;
const BLOCK_EXCEPT: u8 = 0;
const BLOCK_FINALLY: u8 = 1;

/// One active loop, so `break` / `continue` have somewhere to go. Before this
/// existed both statements emitted `JUMP_ABSOLUTE 0` — i.e. they restarted the
/// module from bytecode offset 0 (`break` inside a `for` looked like an
/// infinite loop and the loop body re-ran from the top of the program).
#[derive(Clone, Copy)]
struct LoopCtx {
    /// Where `continue` jumps: the condition (while) or LOAD_NEXT (for).
    cont_target: u16,
    /// A `for` loop keeps its iterator in a stack slot; `break` must drop it.
    has_iter: bool,
    /// Arg offsets of `break` jumps, patched once the loop end is known.
    break_offs: [u16; MAX_LOOP_JUMPS],
    n_break: usize,
    /// `try` blocks open at loop entry. `break` / `continue` leave those
    /// frames' handler blocks behind unless they pop them explicitly.
    blocks: u16,
}

/// Constant-pool entry. `Str` points into the arena (the parser already owns
/// the bytes), so a const never copies string payloads.
#[derive(Clone, Copy)]
enum ConstVal {
    None,
    Bool(bool),
    Int(i64),
    Float(f64),
    Str(*const u8, u16),
    /// A nested code object: `def` bodies. Points into the arena at a blob in
    /// the same layout as the module code object, so the VM can load it with
    /// the same parser (recursively) and hand it to MAKE_FUNCTION.
    Code(*const u8, u32),
}

impl ConstVal {
    fn same(&self, other: &ConstVal) -> bool {
        match (self, other) {
            (ConstVal::None, ConstVal::None) => true,
            (ConstVal::Bool(a), ConstVal::Bool(b)) => a == b,
            (ConstVal::Int(a), ConstVal::Int(b)) => a == b,
            (ConstVal::Float(a), ConstVal::Float(b)) => a.to_bits() == b.to_bits(),
            (ConstVal::Str(a, an), ConstVal::Str(b, bn)) => {
                if an != bn { return false; }
                let mut i = 0usize;
                while i < *an as usize {
                    let ca = unsafe { core::ptr::read((*a).add(i)) };
                    let cb = unsafe { core::ptr::read((*b).add(i)) };
                    if ca != cb { return false; }
                    i += 1;
                }
                true
            }
            (ConstVal::Code(a, an), ConstVal::Code(b, bn)) => a == b && an == bn,
            _ => false,
        }
    }
}

/// A jump placeholder: we record (bytecode-offset-of-arg, target-offset).
#[repr(C)]
#[derive(Clone, Copy)]
struct Jump {
    bc_off: u16,      /* bytecode offset of the arg (u16 LE) */
    target: u16,      /* absolute bytecode offset to jump to */
}

/// Byte-for-byte name comparison. Every identifier occurrence in the source is
    /// its own slice of the input buffer, so two mentions of the same name never
    /// share an address; pointer equality would treat them as different names.
    fn name_eq(a: *const u8, alen: u16, b: *const u8, blen: u16) -> bool {
        if a.is_null() || b.is_null() || alen != blen { return false; }
        let mut i = 0usize;
        while i < alen as usize {
            if unsafe { core::ptr::read(a.add(i)) } != unsafe { core::ptr::read(b.add(i)) } {
                return false;
            }
            i += 1;
        }
        true
    }

pub struct Compiler<'a> {
    /// Raw pointer instead of `&'a mut Arena`: compiling the body of a `def`
    /// needs a second compiler over the same arena while `self` is still
    /// alive, which two mutable borrows cannot express.
    arena: *mut Arena,
    /// True while compiling a function body. Bound names then live in the
    /// frame's `locals[]` (STORE_FAST) and every other name is a global, which
    /// is CPython's rule — module scope keeps talking to the globals dict.
    in_function: bool,
    /// Positional parameter count of the code object being built; it goes into
    /// the blob header so `py_call` can check `f(1, 2)` against `def f(a)`.
    nargs: u16,
    /// Local slot that receives `*args` (0xFFFF = the signature has none), and
    /// the one that receives `**kwargs`. Both go into the blob header so the
    /// callers can pack the extra values instead of rejecting the call.
    vararg_idx: u16,
    kwarg_idx: u16,
    _lt: core::marker::PhantomData<&'a mut Arena>,
    bc: [u8; MAX_CODE_BYTES],
    bc_len: usize,

    /// Enclosing scope compiler (NULL at module level). A raw pointer for the
    /// same reason as `arena`: a `def` body is compiled by a second compiler
    /// while the enclosing one is still alive, and the inner one has to be able
    /// to ask "is this name bound in some enclosing function?" and to tell it
    /// "that local of yours is captured". Without this every nested function
    /// read an outer local as a global, i.e. NameError at run time.
    parent: *mut Compiler<'a>,
    /// Names this code object takes from the enclosing frame (co_freevars).
    free_names: [*const u8; MAX_VARNAMES],
    free_lens: [u16; MAX_VARNAMES],
    n_free: usize,
    /// Locals of this code object that a nested `def` / `class` reads
    /// (co_cellvars). Their bytecode is rewritten to the DEREF opcodes once
    /// the whole body has been compiled — a nested `def` can appear after the
    /// first use of the variable, so the set is only complete at the end.
    cell_names: [*const u8; MAX_VARNAMES],
    cell_lens: [u16; MAX_VARNAMES],
    n_cells: usize,

    /* scope — collected from `global x` / `nonlocal x` / function def args */
    global_names: [*const u8; MAX_VARNAMES],
    global_lens: [u16; MAX_VARNAMES],
    n_globals: usize,

    nonlocal_names: [*const u8; MAX_VARNAMES],
    nonlocal_lens: [u16; MAX_VARNAMES],
    n_nonlocals: usize,

    varnames: [*const u8; MAX_VARNAMES],
    varname_lens: [u16; MAX_VARNAMES],
    n_varnames: usize,

    /* names table */
    names: [*const u8; MAX_NAMES],
    name_lens: [u16; MAX_NAMES],
    n_names: usize,

    /* constant pool */
    consts: [ConstVal; MAX_CONSTS],
    n_consts: usize,

    /* jump backpatch sites */
    jumps: [Jump; MAX_JUMPS],
    n_jumps: usize,

    /* enclosing loops (innermost last) */
    loops: [LoopCtx; MAX_LOOPS],
    n_loops: usize,

    /* live `try` handler blocks; break/continue must pop the ones they cross */
    nblocks: u16,
    /// Kind of each live block (0 = except, 1 = finally), so `break` /
    /// `continue` can tell "just drop this block" from "this block's finally
    /// body has to run on the way out". Kept in step with `nblocks`.
    block_kinds: [u8; MAX_BLOCKS],

    pub had_error: bool,

    /// 1 = a `def` in this module has a signature Python would reject as a
    /// SyntaxError (`def f(a=1, b)`). `compile_module()` then answers NULL so
    /// the caller reports a compile error; compiling it anyway would bind `b`
    /// to `a`'s default and run the program with the wrong meaning.
    bad_signature: bool,
}

impl<'a> Compiler<'a> {
    pub fn new(arena: &'a mut Arena) -> Compiler<'a> {
        let p = arena as *mut Arena;
        Compiler {
            arena: p,
            in_function: false,
            nargs: 0,
            vararg_idx: 0xFFFF,
            kwarg_idx: 0xFFFF,
            _lt: core::marker::PhantomData,
            bc: [0u8; MAX_CODE_BYTES],
            bc_len: 0,
            parent: core::ptr::null_mut(),
            free_names: [core::ptr::null_mut(); MAX_VARNAMES],
            free_lens: [0u16; MAX_VARNAMES],
            n_free: 0,
            cell_names: [core::ptr::null_mut(); MAX_VARNAMES],
            cell_lens: [0u16; MAX_VARNAMES],
            n_cells: 0,
            global_names: [core::ptr::null_mut(); MAX_VARNAMES],
            global_lens: [0u16; MAX_VARNAMES],
            n_globals: 0,
            nonlocal_names: [core::ptr::null_mut(); MAX_VARNAMES],
            nonlocal_lens: [0u16; MAX_VARNAMES],
            n_nonlocals: 0,
            varnames: [core::ptr::null_mut(); MAX_VARNAMES],
            varname_lens: [0u16; MAX_VARNAMES],
            n_varnames: 0,
            names: [core::ptr::null_mut(); MAX_NAMES],
            name_lens: [0u16; MAX_NAMES],
            n_names: 0,
            consts: [ConstVal::None; MAX_CONSTS],
            n_consts: 0,
            jumps: [Jump { bc_off: 0, target: 0 }; MAX_JUMPS],
            n_jumps: 0,
            loops: [LoopCtx { cont_target: 0, has_iter: false, break_offs: [0; MAX_LOOP_JUMPS], n_break: 0, blocks: 0 }; MAX_LOOPS],
            n_loops: 0,
            nblocks: 0,
            block_kinds: [BLOCK_EXCEPT; MAX_BLOCKS],
            had_error: false,
            bad_signature: false,
        }
    }

    /// Second compiler over an arena that `self` already borrows. Used for the
    /// body of a `def`, which needs its own bytecode, names and varnames.
    unsafe fn new_nested(arena: *mut Arena) -> Compiler<'a> {
        let mut c = Compiler {
            arena,
            in_function: true,
            nargs: 0,
            vararg_idx: 0xFFFF,
            kwarg_idx: 0xFFFF,
            _lt: core::marker::PhantomData,
            bc: [0u8; MAX_CODE_BYTES],
            bc_len: 0,
            parent: core::ptr::null_mut(),
            free_names: [core::ptr::null_mut(); MAX_VARNAMES],
            free_lens: [0u16; MAX_VARNAMES],
            n_free: 0,
            cell_names: [core::ptr::null_mut(); MAX_VARNAMES],
            cell_lens: [0u16; MAX_VARNAMES],
            n_cells: 0,
            global_names: [core::ptr::null_mut(); MAX_VARNAMES],
            global_lens: [0u16; MAX_VARNAMES],
            n_globals: 0,
            nonlocal_names: [core::ptr::null_mut(); MAX_VARNAMES],
            nonlocal_lens: [0u16; MAX_VARNAMES],
            n_nonlocals: 0,
            varnames: [core::ptr::null_mut(); MAX_VARNAMES],
            varname_lens: [0u16; MAX_VARNAMES],
            n_varnames: 0,
            names: [core::ptr::null_mut(); MAX_NAMES],
            name_lens: [0u16; MAX_NAMES],
            n_names: 0,
            consts: [ConstVal::None; MAX_CONSTS],
            n_consts: 0,
            jumps: [Jump { bc_off: 0, target: 0 }; MAX_JUMPS],
            n_jumps: 0,
            loops: [LoopCtx { cont_target: 0, has_iter: false, break_offs: [0; MAX_LOOP_JUMPS], n_break: 0, blocks: 0 }; MAX_LOOPS],
            n_loops: 0,
            nblocks: 0,
            block_kinds: [BLOCK_EXCEPT; MAX_BLOCKS],
            had_error: false,
            bad_signature: false,
        };
        c.nblocks = 0;
        c
    }

    fn arena_mut(&mut self) -> &mut Arena {
        unsafe { &mut *self.arena }
    }

    pub fn reset(&mut self) {
        self.bc_len = 0;
        self.n_globals = 0;
        self.n_nonlocals = 0;
        self.n_varnames = 0;
        self.n_names = 0;
        self.n_consts = 0;
        self.n_jumps = 0;
        self.nblocks = 0;
        self.n_free = 0;
        self.n_cells = 0;
        self.vararg_idx = 0xFFFF;
        self.kwarg_idx = 0xFFFF;
    }

    /// Compile a module-level node (a `TupleNode` of statements).
    pub unsafe fn compile_module(&mut self, node: *mut u8) -> *mut u8 {
        self.collect_scopes(node);
        self.compile_stmts(node);
        self.emit(OP_RETURN_VALUE, 0);
        self.fixup_jumps();
        if self.bad_signature {
            /* A `def` whose signature Python rejects (`def f(a=1, b)`). Running
             * the module anyway would hand `b` the default meant for `a`. */
            return core::ptr::null_mut();
        }
        self.build_code_obj()
    }

    /* ================================================================
     * Scope collection (first pass — walks AST to collect names/varnames)
     * ================================================================ */

    unsafe fn collect_scopes(&mut self, node: *mut u8) {
        if node.is_null() { return; }
        let kind = unsafe { kind_of(node) };
        match kind {
            AstKind::TupleNode => {
                let t = node as *const TupleNode;
                for i in 0..unsafe { (*t).n } as usize {
                    self.collect_scopes(unsafe { *(*t).elts.add(i) });
                }
            }
            AstKind::Identifier => {
                let id = node as *const IdentifierNode;
                self.add_name((*id).name, (*id).len);
            }
            AstKind::FunctionDef => {
                /* The body is compiled by its own compiler (see
                 * `compile_function_body`), so only the binding of the name is
                 * visible here. Before this the enclosing scope also pulled in
                 * the parameters as *its own* varnames and scanned the body for
                 * names — one flat variable table shared by every function. */
                let fd = node as *const FunctionDefNode;
                self.add_name((*fd).name, (*fd).name_len);
            }
            AstKind::ClassDef => {
                let cd = node as *const ClassDefNode;
                self.add_name((*cd).name, (*cd).name_len);
                for i in 0..(*cd).nbases as usize {
                    self.collect_scopes(unsafe { *(*cd).bases.add(i) });
                }
                for i in 0..(*cd).nbody as usize {
                    self.collect_scopes(unsafe { *(*cd).body.add(i) });
                }
            }
            AstKind::Global => {
                let gn = node as *const GlobalNode;
                for i in 0..(*gn).n as usize {
                    let name = unsafe { *(*gn).names.add(i) };
                    let len = unsafe { *(*gn).lens.add(i) };
                    self.add_global(name, len);
                    self.add_name(name, len);
                }
            }
            AstKind::Nonlocal => {
                let nn = node as *const NonlocalNode;
                for i in 0..(*nn).n as usize {
                    let name = unsafe { *(*nn).names.add(i) };
                    let len = unsafe { *(*nn).lens.add(i) };
                    self.add_nonlocal(name, len);
                }
            }
            /* recurse into compound statements and expressions */
            AstKind::If => {
                let i = node as *const IfNode;
                self.collect_scopes((*i).cond);
                for j in 0..(*i).nbody as usize { self.collect_scopes(unsafe { *(*i).body.add(j) }); }
                for j in 0..(*i).nor as usize { self.collect_scopes(unsafe { *(*i).orelse.add(j) }); }
            }
            AstKind::While => {
                let w = node as *const WhileNode;
                self.collect_scopes((*w).cond);
                for j in 0..(*w).nbody as usize { self.collect_scopes(unsafe { *(*w).body.add(j) }); }
                for j in 0..(*w).nor as usize { self.collect_scopes(unsafe { *(*w).orelse.add(j) }); }
            }
            AstKind::For => {
                let f = node as *const ForNode;
                self.collect_scopes((*f).target);
                self.collect_scopes((*f).iter);
                for j in 0..(*f).nbody as usize { self.collect_scopes(unsafe { *(*f).body.add(j) }); }
                for j in 0..(*f).nor as usize { self.collect_scopes(unsafe { *(*f).orelse.add(j) }); }
            }
            AstKind::Try => {
                let t = node as *const TryNode;
                for j in 0..(*t).nbody as usize { self.collect_scopes(unsafe { *(*t).body.add(j) }); }
                for j in 0..(*t).nexcepts as usize {
                    let c_ptr: *const ExceptClause = unsafe { (*t).excepts.add(j) };
                    let c = unsafe { &*c_ptr };
                    if !c.exc_type.is_null() { self.collect_scopes(c.exc_type); }
                    for k in 0..c.nbody as usize { self.collect_scopes(unsafe { *c.body.add(k) }); }
                }
                for j in 0..(*t).nor as usize { self.collect_scopes(unsafe { *(*t).orelse.add(j) }); }
                for j in 0..(*t).nfin as usize { self.collect_scopes(unsafe { *(*t).finally.add(j) }); }
            }
            AstKind::With => {
                let w = node as *const WithNode;
                for i in 0..(*w).nitems as usize {
                    let it_ptr: *const WithItem = unsafe { (*w).items.add(i) };
                    let it = unsafe { &*it_ptr };
                    self.collect_scopes(it.expr);
                    if !it.var.is_null() { self.collect_scopes(it.var); }
                }
                for j in 0..(*w).nbody as usize { self.collect_scopes(unsafe { *(*w).body.add(j) }); }
            }
            AstKind::Return => { let r = node as *const ReturnNode; if !(*r).value.is_null() { self.collect_scopes((*r).value); } }
            AstKind::Yield => { let y = node as *const YieldNode; if !(*y).value.is_null() { self.collect_scopes((*y).value); } }
            AstKind::Raise => { let r = node as *const RaiseNode; if !(*r).exc.is_null() { self.collect_scopes((*r).exc); } if !(*r).cause.is_null() { self.collect_scopes((*r).cause); } }
            AstKind::Assert => {
                let an = node as *const AssertNode;
                self.collect_scopes((*an).test);
                if !(*an).msg.is_null() { self.collect_scopes((*an).msg); }
            }
            AstKind::Import | AstKind::ImportFrom => {}
            AstKind::Assign => {
                let a = node as *const AssignNode;
                for i in 0..(*a).ntargets as usize { self.collect_scopes(unsafe { *(*a).targets.add(i) }); }
                self.collect_scopes((*a).value);
            }
            AstKind::AugAssign => { let a = node as *const AugAssignNode; self.collect_scopes((*a).target); self.collect_scopes((*a).value); }
            AstKind::Delete => { let d = node as *const DeleteNode; for i in 0..(*d).n as usize { self.collect_scopes(unsafe { *(*d).targets.add(i) }); } }
            AstKind::ExprStmt => { let e = node as *const ExprStmtNode; self.collect_scopes((*e).expr); }
            AstKind::Attribute => { let a = node as *const AttributeNode; self.collect_scopes((*a).value); self.add_name((*a).attr, (*a).attr_len); }
            AstKind::BinOp => { let b = node as *const BinOpNode; self.collect_scopes((*b).left); self.collect_scopes((*b).right); }
            AstKind::UnaryOp => { let u = node as *const UnaryOpNode; self.collect_scopes((*u).operand); }
            /* `*a` / `**a` inside a literal: the operand still has to be
             * walked, otherwise a name that only appears there never reaches
             * the names table and compiles to a null load. */
            AstKind::Starred => { let s = node as *const StarredNode; self.collect_scopes((*s).operand); }
            AstKind::Compare => { let c = node as *const CompareNode; self.collect_scopes((*c).left); self.collect_scopes((*c).right); }
            AstKind::CompareChain => { let c = node as *const CompareChainNode; for i in 0..=(*c).n as usize { self.collect_scopes(unsafe { *(*c).operands.add(i) }); } }
            AstKind::Slice => {
                let s = node as *const SliceNode;
                let m = (*s).mask;
                self.collect_scopes((*s).value);
                if m & SLICE_LOWER != 0 { self.collect_scopes((*s).lower); }
                if m & SLICE_UPPER != 0 { self.collect_scopes((*s).upper); }
                if m & SLICE_STEP != 0 { self.collect_scopes((*s).step); }
            }
            AstKind::BoolOp => { let b = node as *const BoolOpNode; for i in 0..(*b).n as usize { self.collect_scopes(unsafe { *(*b).values.add(i) }); } }
            AstKind::Call => { let c = node as *const CallNode; self.collect_scopes((*c).func); for i in 0..(*c).nargs as usize { self.collect_scopes(unsafe { *(*c).args.add(i) }); } for k in 0..(*c).nkw as usize { self.collect_scopes(unsafe { *(*c).kwvals.add(k) }); } }
            AstKind::Subscript => { let s = node as *const SubscriptNode; self.collect_scopes((*s).value); self.collect_scopes((*s).slice); }
            AstKind::ListNode | AstKind::SetNode => { let t = node as *const TupleNode; for i in 0..(*t).n as usize { self.collect_scopes(unsafe { *(*t).elts.add(i) }); } }
            AstKind::DictNode => { let d = node as *const DictNode; for i in 0..(*d).n as usize { self.collect_scopes(unsafe { *(*d).keys.add(i) }); self.collect_scopes(unsafe { *(*d).values.add(i) }); } }
            /* Every expression inside a comprehension still has to be walked:
             * a name that only appears there (`[f(x) for x in y]`) would
             * otherwise never reach the names table. */
            AstKind::Comp => {
                let c = node as *const CompNode;
                if !(*c).elt.is_null() { self.collect_scopes((*c).elt); }
                if !(*c).key.is_null() { self.collect_scopes((*c).key); }
                for i in 0..(*c).nclauses as usize {
                    self.collect_scopes(unsafe { *(*c).iters.add(i) });
                    let ni = *(*c).nifs.add(i) as usize;
                    let base = *(*c).ifs.add(i);
                    for k in 0..ni { self.collect_scopes(unsafe { *base.add(k) }); }
                }
            }
            _ => {}
        }
    }

    fn add_name(&mut self, p: *const u8, len: u16) {
        if p.is_null() { return; }
        for i in 0..self.n_names {
            if self.names[i] == p && self.name_lens[i] == len { return; }
        }
        if self.n_names < MAX_NAMES {
            self.names[self.n_names] = p;
            self.name_lens[self.n_names] = len;
            self.n_names += 1;
        }
    }
    fn add_global(&mut self, p: *const u8, len: u16) {
        if p.is_null() { return; }
        for i in 0..self.n_globals {
            if name_eq(self.global_names[i], self.global_lens[i], p, len) { return; }
        }
        if self.n_globals < MAX_VARNAMES {
            self.global_names[self.n_globals] = p;
            self.global_lens[self.n_globals] = len;
            self.n_globals += 1;
        }
    }
    fn add_nonlocal(&mut self, p: *const u8, len: u16) {
        if p.is_null() { return; }
        for i in 0..self.n_nonlocals {
            if name_eq(self.nonlocal_names[i], self.nonlocal_lens[i], p, len) { return; }
        }
        if self.n_nonlocals < MAX_VARNAMES {
            self.nonlocal_names[self.n_nonlocals] = p;
            self.nonlocal_lens[self.n_nonlocals] = len;
            self.n_nonlocals += 1;
        }
    }
    fn add_varname(&mut self, p: *const u8, len: u16) {
        if p.is_null() { return; }
        for i in 0..self.n_varnames {
            if name_eq(self.varnames[i], self.varname_lens[i], p, len) { return; }
        }
        if self.n_varnames < MAX_VARNAMES {
            self.varnames[self.n_varnames] = p;
            self.varname_lens[self.n_varnames] = len;
            self.n_varnames += 1;
        }
    }
    /* ================================================================
     * Function scope (second pass — only for `def` bodies)
     * ================================================================ */

    /// Exact varname lookup. Names are compared by bytes, not by pointer: every
    /// occurrence of an identifier in the source is its own `&src[a..b]` slice,
    /// so the parameter `a` in `def f(a)` and the use of `a` inside the body are
    /// different addresses holding the same text. Comparing pointers made every
    /// parameter invisible to the body (it compiled to LOAD_GLOBAL and read the
    /// module variable instead).
    fn find_varname(&self, p: *const u8, len: u16) -> Option<u16> {
        for i in 0..self.n_varnames {
            if name_eq(self.varnames[i], self.varname_lens[i], p, len) { return Some(i as u16); }
        }
        None
    }

    /// Bind a name in the current function scope. `global x` wins, and a name
    /// declared `nonlocal` also stays out of `locals[]`.
    fn add_local(&mut self, p: *const u8, len: u16) {
        if p.is_null() || self.is_global(p, len) || self.is_nonlocal(p, len) { return; }
        self.add_varname(p, len);
    }

    /// Walk statements collecting `global` / `nonlocal` first, so a name is
    /// never classified as a local just because the assignment came first.
    unsafe fn collect_decls(&mut self, node: *mut u8) {
        if node.is_null() { return; }
        let kind = unsafe { kind_of(node) };
        match kind {
            AstKind::TupleNode => {
                let t = node as *const TupleNode;
                for i in 0..unsafe { (*t).n } as usize {
                    self.collect_decls(unsafe { *(*t).elts.add(i) });
                }
            }
            AstKind::Global => {
                let gn = node as *const GlobalNode;
                for i in 0..(*gn).n as usize {
                    self.add_global(unsafe { *(*gn).names.add(i) }, unsafe { *(*gn).lens.add(i) });
                }
            }
            AstKind::Nonlocal => {
                let nn = node as *const NonlocalNode;
                for i in 0..(*nn).n as usize {
                    self.add_nonlocal(unsafe { *(*nn).names.add(i) }, unsafe { *(*nn).lens.add(i) });
                }
            }
            AstKind::FunctionDef => {}
            AstKind::ClassDef => {}
            AstKind::For => {
                let f = node as *const ForNode;
                for i in 0..(*f).nbody as usize { self.collect_decls(unsafe { *(*f).body.add(i) }); }
                for i in 0..(*f).nor as usize { self.collect_decls(unsafe { *(*f).orelse.add(i) }); }
            }
            AstKind::While => {
                let w = node as *const WhileNode;
                for i in 0..(*w).nbody as usize { self.collect_decls(unsafe { *(*w).body.add(i) }); }
                for i in 0..(*w).nor as usize { self.collect_decls(unsafe { *(*w).orelse.add(i) }); }
            }
            AstKind::If => {
                let i2 = node as *const IfNode;
                for i in 0..(*i2).nbody as usize { self.collect_decls(unsafe { *(*i2).body.add(i) }); }
                for i in 0..(*i2).nor as usize { self.collect_decls(unsafe { *(*i2).orelse.add(i) }); }
            }
            AstKind::Try => {
                let t = node as *const TryNode;
                for i in 0..(*t).nbody as usize { self.collect_decls(unsafe { *(*t).body.add(i) }); }
                for i in 0..(*t).orelse as usize { self.collect_decls(unsafe { *(*t).orelse.add(i) }); }
                for i in 0..(*t).nfin as usize { self.collect_decls(unsafe { *(*t).finally.add(i) }); }
                for i in 0..(*t).nexcepts as usize {
                    let ec = unsafe { (*t).excepts.add(i) };
                    for j in 0..unsafe { (*ec).nbody } as usize {
                        self.collect_decls(unsafe { *(*ec).body.add(j) });
                    }
                }
            }
            AstKind::With => {
                let w = node as *const WithNode;
                for i in 0..(*w).nbody as usize { self.collect_decls(unsafe { *(*w).body.add(i) }); }
            }
            _ => {}
        }
    }

    /// Collect every name *bound* in this function body: assignments, loop and
    /// with targets, `except ... as e`, nested `def`/`class`, imports. These
    /// become `locals[]` slots; everything else stays a global reference.
    unsafe fn collect_locals(&mut self, node: *mut u8) {
        if node.is_null() { return; }
        let kind = unsafe { kind_of(node) };
        match kind {
            AstKind::TupleNode => {
                let t = node as *const TupleNode;
                for i in 0..unsafe { (*t).n } as usize {
                    self.collect_locals(unsafe { *(*t).elts.add(i) });
                }
            }
            AstKind::Assign => {
                let a = node as *const AssignNode;
                for i in 0..(*a).ntargets as usize {
                    self.collect_bind_target(unsafe { *(*a).targets.add(i) });
                }
            }
            AstKind::AugAssign => {
                let a = node as *const AugAssignNode;
                self.collect_bind_target((*a).target);
            }
            AstKind::Delete => {
                let d = node as *const DeleteNode;
                for i in 0..(*d).n as usize {
                    self.collect_bind_target(unsafe { *(*d).targets.add(i) });
                }
            }
            AstKind::For => {
                let f = node as *const ForNode;
                self.collect_bind_target((*f).target);
                for i in 0..(*f).nbody as usize { self.collect_locals(unsafe { *(*f).body.add(i) }); }
                for i in 0..(*f).nor as usize { self.collect_locals(unsafe { *(*f).orelse.add(i) }); }
            }
            AstKind::While => {
                let w = node as *const WhileNode;
                for i in 0..(*w).nbody as usize { self.collect_locals(unsafe { *(*w).body.add(i) }); }
                for i in 0..(*w).nor as usize { self.collect_locals(unsafe { *(*w).orelse.add(i) }); }
            }
            AstKind::If => {
                let i2 = node as *const IfNode;
                for i in 0..(*i2).nbody as usize { self.collect_locals(unsafe { *(*i2).body.add(i) }); }
                for i in 0..(*i2).nor as usize { self.collect_locals(unsafe { *(*i2).orelse.add(i) }); }
            }
            AstKind::Try => {
                let t = node as *const TryNode;
                for i in 0..(*t).nbody as usize { self.collect_locals(unsafe { *(*t).body.add(i) }); }
                for i in 0..(*t).orelse as usize { self.collect_locals(unsafe { *(*t).orelse.add(i) }); }
                for i in 0..(*t).nfin as usize { self.collect_locals(unsafe { *(*t).finally.add(i) }); }
                for i in 0..(*t).nexcepts as usize {
                    let ec = unsafe { (*t).excepts.add(i) };
                    /* `except E as e:` binds e for the handler, and CPython
                     * keeps that binding for the whole function. */
                    if !unsafe { (*ec).as_name }.is_null() {
                        self.add_local(unsafe { (*ec).as_name }, unsafe { (*ec).as_len });
                    }
                    for j in 0..unsafe { (*ec).nbody } as usize {
                        self.collect_locals(unsafe { *(*ec).body.add(j) });
                    }
                }
            }
            AstKind::With => {
                let w = node as *const WithNode;
                for i in 0..(*w).nitems as usize {
                    let it = unsafe { (*w).items.add(i) };
                    let var = unsafe { (*it).var };
                    if !var.is_null() { self.collect_bind_target(var); }
                }
                for i in 0..(*w).nbody as usize { self.collect_locals(unsafe { *(*w).body.add(i) }); }
            }
            AstKind::FunctionDef => {
                let fd = node as *const FunctionDefNode;
                self.add_local((*fd).name, (*fd).name_len);
            }
            AstKind::ClassDef => {
                let cd = node as *const ClassDefNode;
                self.add_local((*cd).name, (*cd).name_len);
            }
            AstKind::Import => {
                let im = node as *const ImportNode;
                for i in 0..(*im).n as usize {
                    let as_name = unsafe { *(*im).as_names.add(i) };
                    if !as_name.is_null() {
                        self.add_local(as_name, unsafe { *(*im).as_lens.add(i) });
                    }
                }
            }
            AstKind::ImportFrom => {
                let im = node as *const ImportFromNode;
                for i in 0..(*im).n as usize {
                    let name = unsafe { *(*im).names.add(i) };
                    let len = unsafe { *(*im).name_lens.add(i) };
                    self.add_local(name, len);
                }
            }
            _ => {}
        }
    }

    /// Store/delete target → the names it binds (`a`, `(a, b)`, `[a, *b]`).
    unsafe fn collect_bind_target(&mut self, node: *mut u8) {
        if node.is_null() { return; }
        let kind = unsafe { kind_of(node) };
        match kind {
            AstKind::Identifier => {
                let id = node as *const IdentifierNode;
                self.add_local((*id).name, (*id).len);
            }
            AstKind::TupleNode | AstKind::ListNode => {
                let t = node as *const TupleNode;
                for i in 0..unsafe { (*t).n } as usize {
                    self.collect_bind_target(unsafe { *(*t).elts.add(i) });
                }
            }
            AstKind::Starred => {
                let s = node as *const StarredNode;
                self.collect_bind_target(unsafe { (*s).operand });
            }
            _ => {}
        }
    }

    /// Compile a `def` body into its own code object and return it as a
    /// constant. The parameters occupy `locals[0..n]` in source order, which is
    /// exactly where `py_call` copies the argument values.
    unsafe fn compile_function_body(&mut self, fd: *const FunctionDefNode) -> ConstVal {
        let mut sub = unsafe { Compiler::new_nested(self.arena) };
        sub.in_function = true;
        /* Enclosing scope for closure lookup; see Compiler::parent. */
        sub.parent = self as *mut Compiler;
        sub.nargs = unsafe { (*fd).nargs };
        for i in 0..self.nargs_of(fd) {
            let name = unsafe { *(*fd).args_names.add(i) };
            let len = unsafe { *(*fd).args_lens.add(i) };
            sub.add_local(name, len);
        }
        /* `*args` / `**kwargs` own the locals right after the fixed parameters,
         * so the caller can find them by index. `add_local` dedups by text, so
         * the index is read back rather than assumed. */
        if unsafe { (*fd).has_vararg } != 0 {
            let name = unsafe { (*fd).vararg_name };
            let len = unsafe { (*fd).vararg_len };
            sub.add_local(name, len);
            sub.vararg_idx = sub.find_varname(name, len).unwrap_or(0xFFFF);
        }
        if unsafe { (*fd).has_kwarg } != 0 {
            let name = unsafe { (*fd).kwarg_name };
            let len = unsafe { (*fd).kwarg_len };
            sub.add_local(name, len);
            sub.kwarg_idx = sub.find_varname(name, len).unwrap_or(0xFFFF);
        }
        for i in 0..unsafe { (*fd).nbody } as usize {
            sub.collect_decls(unsafe { *(*fd).body.add(i) });
        }
        for i in 0..unsafe { (*fd).nbody } as usize {
            sub.collect_locals(unsafe { *(*fd).body.add(i) });
        }
        for i in 0..unsafe { (*fd).nbody } as usize {
            sub.compile_stmt(unsafe { *(*fd).body.add(i) });
        }
        /* Falling off the end of a function returns None. */
        let none = sub.add_const(ConstVal::None);
        sub.emit(OP_LOAD_CONST, none);
        sub.emit(OP_RETURN_VALUE, 0);
        sub.fixup_jumps();
        /* Locals now known to be captured (their cells were requested while
         * the nested defs above were compiled) have to go through DEREF. */
        sub.rewrite_cells();
        let total = sub.blob_len() as u32;
        let code = sub.build_code_obj();
        if code.is_null() || sub.had_error {
            self.had_error = true;
            return ConstVal::None;
        }
        if sub.bad_signature { self.bad_signature = true; }
        ConstVal::Code(code as *const u8, total)
    }

    /// Compile a `class` body into its own code object. The body runs against a
    /// fresh namespace dict (see OP_BUILD_CLASS), so every binding is a
    /// STORE_NAME and every read a LOAD_NAME — which is exactly what a
    /// compiler with `in_function == false` already emits. Before this the
    /// body was never compiled: `class Point: x = 1` produced a class with no
    /// attributes, and methods simply did not exist.
    unsafe fn compile_class_body(&mut self, cd: *const ClassDefNode) -> ConstVal {
        let mut sub = unsafe { Compiler::new_nested(self.arena) };
        sub.in_function = false;
        /* A class body is its own scope but not a function scope: it can still
         * read the enclosing function's locals (`def make(n): class L: tag =
         * n`), which is what co_freevars is for. */
        sub.parent = self as *mut Compiler;
        /* Names must be interned before they are referenced: name_index() is a
         * pointer lookup that answers 0 for anything missing, i.e. names[0]. */
        for i in 0..unsafe { (*cd).nbody } as usize {
            sub.collect_scopes(unsafe { *(*cd).body.add(i) });
        }
        for i in 0..unsafe { (*cd).nbody } as usize {
            sub.compile_stmt(unsafe { *(*cd).body.add(i) });
        }
        let none = sub.add_const(ConstVal::None);
        sub.emit(OP_LOAD_CONST, none);
        sub.emit(OP_RETURN_VALUE, 0);
        sub.fixup_jumps();
        sub.rewrite_cells();
        let total = sub.blob_len() as u32;
        let code = sub.build_code_obj();
        if code.is_null() || sub.had_error {
            self.had_error = true;
            return ConstVal::None;
        }
        if sub.bad_signature { self.bad_signature = true; }
        ConstVal::Code(code as *const u8, total)
    }

    fn nargs_of(&self, fd: *const FunctionDefNode) -> usize {
        unsafe { (*fd).nargs as usize }
    }

    /// `lambda a, b=1: a + b` — the body is one expression, so the nested code
    /// object is "evaluate it, return it" instead of the statement suite a
    /// `def` compiles. Parameters land in `locals[0..n]` exactly as py_call
    /// fills them.
    unsafe fn compile_lambda_body(&mut self, lm: *const LambdaNode) -> ConstVal {
        let mut sub = unsafe { Compiler::new_nested(self.arena) };
        sub.in_function = true;
        sub.parent = self as *mut Compiler;
        sub.nargs = unsafe { (*lm).nargs };
        for i in 0..unsafe { (*lm).nargs } as usize {
            let name = unsafe { *(*lm).args_names.add(i) };
            let len = unsafe { *(*lm).args_lens.add(i) };
            sub.add_local(name, len);
        }
        let body = unsafe { (*lm).body };
        if body.is_null() {
            self.had_error = true;
            return ConstVal::None;
        }
        /* A nested lambda / comprehension inside the body still has to be able
         * to see this scope's parameters as cells. */
        sub.collect_scopes(body);
        sub.compile_expr(body);
        sub.emit(OP_RETURN_VALUE, 0);
        sub.fixup_jumps();
        sub.rewrite_cells();
        let total = sub.blob_len() as u32;
        let code = sub.build_code_obj();
        if code.is_null() || sub.had_error {
            self.had_error = true;
            return ConstVal::None;
        }
        if sub.bad_signature { self.bad_signature = true; }
        ConstVal::Code(code as *const u8, total)
    }

    fn name_index(&self, p: *const u8) -> u16 {
        for i in 0..self.n_names { if self.names[i] == p { return i as u16; } }
        0
    }
    /// Intern a constant, returning its pool index. Emitting a literal used to
    /// always be `LOAD_CONST 0`, so every program pushed constant #0 whatever
    /// it had written.
    fn add_const(&mut self, c: ConstVal) -> u16 {
        for i in 0..self.n_consts {
            if self.consts[i].same(&c) { return i as u16; }
        }
        if self.n_consts >= MAX_CONSTS {
            self.had_error = true;
            return 0;
        }
        self.consts[self.n_consts] = c;
        self.n_consts += 1;
        (self.n_consts - 1) as u16
    }
    fn varname_index(&self, p: *const u8) -> u16 {
        for i in 0..self.n_varnames { if self.varnames[i] == p { return i as u16; } }
        0
    }
    fn is_global(&self, p: *const u8, len: u16) -> bool {
        for i in 0..self.n_globals {
            if name_eq(self.global_names[i], self.global_lens[i], p, len) { return true; }
        }
        false
    }
    fn is_nonlocal(&self, p: *const u8, len: u16) -> bool {
        for i in 0..self.n_nonlocals {
            if name_eq(self.nonlocal_names[i], self.nonlocal_lens[i], p, len) { return true; }
        }
        false
    }

    /* ================================================================
     * Closures — cells (co_cellvars) and free variables (co_freevars)
     *
     * A local of a function is only allowed to live in `locals[]` when nothing
     * nested reads it: that array dies with the frame. Every local that a
     * nested `def` / `class` body reads becomes a *cell* — a one-slot list the
     * nested function keeps a pointer to — and the nested code object lists the
     * name in co_freevars. The frame then resolves it through its own cells or
     * the closure tuple it was called with.
     * ================================================================ */

    fn has_free(&self, p: *const u8, len: u16) -> bool {
        for i in 0..self.n_free {
            if name_eq(self.free_names[i], self.free_lens[i], p, len) { return true; }
        }
        false
    }

    fn has_cell(&self, p: *const u8, len: u16) -> bool {
        for i in 0..self.n_cells {
            if name_eq(self.cell_names[i], self.cell_lens[i], p, len) { return true; }
        }
        false
    }

    /// Record a name this code object takes from an enclosing frame, and tell
    /// the enclosing scopes about it so the name turns into a cell where it is
    /// actually bound.
    unsafe fn register_free(&mut self, p: *const u8, len: u16) {
        if !self.has_free(p, len) && self.n_free < MAX_VARNAMES {
            self.free_names[self.n_free] = p;
            self.free_lens[self.n_free] = len;
            self.n_free += 1;
        }
        if self.parent.is_null() { return; }
        let par = &mut *self.parent;
        if par.find_varname(p, len).is_some() {
            /* Bound right here in the enclosing function: it has to live in a
             * cell from now on. */
            par.add_cell(p, len);
        } else if par.has_free(p, len) {
            /* Already propagated by an earlier nested def. */
        } else if par.enclosing_has(p, len) {
            /* Bound one more level up — pass the request along. */
            par.register_free(p, len);
        }
        /* Otherwise it is a global / builtin: LOAD_GLOBAL handles it. */
    }

    fn add_cell(&mut self, p: *const u8, len: u16) {
        if p.is_null() || self.has_cell(p, len) || self.n_cells >= MAX_VARNAMES { return; }
        self.cell_names[self.n_cells] = p;
        self.cell_lens[self.n_cells] = len;
        self.n_cells += 1;
    }

    /// Is `name` bound by some enclosing *function* scope? Module scope is not
    /// asked: a module binding is a global, i.e. LOAD_GLOBAL.
    fn enclosing_has(&self, p: *const u8, len: u16) -> bool {
        let mut sc: *const Compiler = self.parent;
        while !sc.is_null() {
            let c = unsafe { &*sc };
            if c.find_varname(p, len).is_some() { return true; }
            if c.has_free(p, len) { return true; }
            sc = c.parent;
        }
        false
    }

    /// Rewrite FAST opcodes on captured locals into the DEREF ones. Runs after
    /// the body is compiled because a `def` that captures a variable may come
    /// after the statement that first used it. The DEREF operand is a *name*
    /// index, not a slot: the runtime resolves cells by name, which keeps the
    /// compiler from having to renumber every emitted instruction when a cell
    /// is discovered late.
    fn rewrite_cells(&mut self) {
        if self.n_cells == 0 { return; }
        let mut off = 0usize;
        while off + 3 <= self.bc_len {
            let op = self.bc[off];
            if op == OP_LOAD_FAST || op == OP_STORE_FAST || op == OP_DELETE_FAST {
                let arg = (self.bc[off + 1] as usize) | ((self.bc[off + 2] as usize) << 8);
                if arg < self.n_varnames {
                    let (p, len) = (self.varnames[arg], self.varname_lens[arg]);
                    if self.has_cell(p, len) {
                        self.add_name(p, len);
                        let ni = self.name_index(p);
                        self.bc[off] = if op == OP_LOAD_FAST { OP_LOAD_DEREF }
                                       else if op == OP_STORE_FAST { OP_STORE_DEREF }
                                       else { OP_DELETE_DEREF };
                        self.bc[off + 1] = (ni & 0xFF) as u8;
                        self.bc[off + 2] = ((ni >> 8) & 0xFF) as u8;
                    }
                }
            }
            off += 3;
        }
    }

    /* ================================================================
     * Code emission
     * ================================================================ */

    fn emit(&mut self, op: u8, arg: u16) {
        if self.bc_len + 3 > MAX_CODE_BYTES { self.had_error = true; return; }
        self.bc[self.bc_len] = op;
        self.bc[self.bc_len + 1] = (arg & 0xFF) as u8;
        self.bc[self.bc_len + 2] = ((arg >> 8) & 0xFF) as u8;
        self.bc_len += 3;
    }

    fn emit_placeholder_jump(&mut self, op: u8) -> u16 {
        let arg_off = self.bc_len as u16 + 1;
        self.emit(op, 0xFFFF);
        arg_off
    }

    fn backpatch(&mut self, arg_off: u16, target: u16) {
        if self.n_jumps < MAX_JUMPS {
            self.jumps[self.n_jumps] = Jump { bc_off: arg_off, target };
            self.n_jumps += 1;
        } else {
            let off = arg_off as usize;
            if off + 2 < MAX_CODE_BYTES {
                self.bc[off] = (target & 0xFF) as u8;
                self.bc[off + 1] = ((target >> 8) & 0xFF) as u8;
            }
        }
    }

    fn pc(&self) -> u16 { self.bc_len as u16 }

    /* ---- loops ------------------------------------------------------- */

    fn push_loop(&mut self, cont_target: u16, has_iter: bool) -> usize {
        if self.n_loops >= MAX_LOOPS { self.had_error = true; return usize::MAX; }
        let i = self.n_loops;
        self.loops[i].cont_target = cont_target;
        self.loops[i].has_iter = has_iter;
        self.loops[i].n_break = 0;
        self.loops[i].blocks = self.nblocks;
        self.n_loops += 1;
        i
    }

    /// Close a loop whose `break` sites must land on the *current* pc (after the
    /// `else` clause, which a `break` skips).
    fn end_loop(&mut self, idx: usize) {
        if idx == usize::MAX { if self.n_loops > 0 { self.n_loops -= 1; } return; }
        let end = self.pc();
        let n = self.loops[idx].n_break;
        for k in 0..n {
            let off = self.loops[idx].break_offs[k];
            self.backpatch(off, end);
        }
        self.loops[idx].n_break = 0;
        if self.n_loops > 0 { self.n_loops -= 1; }
    }

    fn emit_break(&mut self) {
        if self.n_loops == 0 {
            /* `break` outside a loop: report it instead of jumping to pc 0,
             * which restarted the whole module. */
            self.had_error = true;
            self.emit(OP_LOAD_CONST, 0);
            return;
        }
        let li = self.n_loops - 1;
        /* Leave any `try:` frames between here and the loop header — a stale
         * handler block would make a *later* exception jump into a handler the
         * program already left (and leak one block per iteration). */
        if self.crosses_finally(self.loops[li].blocks) {
            self.emit_break_through_finally(li);
            return;
        }
        self.pop_blocks_to(self.loops[li].blocks);
        /* A `for` keeps its iterator in a stack slot; leave the loop balanced. */
        if self.loops[li].has_iter { self.emit(OP_POP_TOP, 0); }
        let off = self.emit_placeholder_jump(OP_JUMP_ABSOLUTE);
        if self.loops[li].n_break < MAX_LOOP_JUMPS {
            let k = self.loops[li].n_break;
            self.loops[li].break_offs[k] = off;
            self.loops[li].n_break = k + 1;
        } else {
            self.had_error = true;
        }
    }

    /// `break` that has to run at least one `finally` body first.
    ///
    /// The block stack is *not* popped here: OP_JUMP_UNWIND does it at run time
    /// — dropping the except blocks it crosses and entering each finally body,
    /// exactly like a `return` does. The landing offset is parked in the frame,
    /// so the finally body's trailing RERAISE resumes the jump afterwards.
    ///
    /// A `for` loop still has to drop its iterator cursor after the finally body
    /// has seen the stack. That can't happen between the jump and its landing
    /// point, so the jump lands on a two-instruction trampoline emitted right
    /// after it (unreachable by fall-through, the break always jumps away).
    fn emit_break_through_finally(&mut self, li: usize) {
        self.nblocks = self.loops[li].blocks;
        if self.loops[li].has_iter {
            let tramp = self.pc() + 3;      /* just past the JUMP_UNWIND */
            self.emit(OP_JUMP_UNWIND, tramp);
            self.emit(OP_POP_TOP, 0);
            let off = self.emit_placeholder_jump(OP_JUMP_ABSOLUTE);
            if self.loops[li].n_break < MAX_LOOP_JUMPS {
                let k = self.loops[li].n_break;
                self.loops[li].break_offs[k] = off;
                self.loops[li].n_break = k + 1;
            } else {
                self.had_error = true;
            }
        } else {
            let off = self.emit_placeholder_jump(OP_JUMP_UNWIND);
            if self.loops[li].n_break < MAX_LOOP_JUMPS {
                let k = self.loops[li].n_break;
                self.loops[li].break_offs[k] = off;
                self.loops[li].n_break = k + 1;
            } else {
                self.had_error = true;
            }
        }
    }

    fn emit_continue(&mut self) {
        if self.n_loops == 0 {
            self.had_error = true;
            self.emit(OP_LOAD_CONST, 0);
            return;
        }
        let li = self.n_loops - 1;
        let target = self.loops[li].cont_target;
        if self.crosses_finally(self.loops[li].blocks) {
            /* Same reasoning as emit_break_through_finally. A `continue` needs
             * no trampoline: a `for` header expects the iterator on top of the
             * stack, and the finally body's stack reset puts it back there. */
            self.nblocks = self.loops[li].blocks;
            self.emit(OP_JUMP_UNWIND, target);
            return;
        }
        self.pop_blocks_to(self.loops[li].blocks);
        self.emit(OP_JUMP_ABSOLUTE, target);
    }

    /// True when at least one block between `from` and the innermost one is a
    /// `finally` — those bodies must run before `break` / `continue` may leave.
    fn crosses_finally(&self, from: u16) -> bool {
        let mut i = from;
        while i < self.nblocks {
            if self.block_kinds[i as usize] == BLOCK_FINALLY { return true; }
            i += 1;
        }
        false
    }

    /// Emit one POP_FINALLY per `try` block opened after `target` depth.
    fn pop_blocks_to(&mut self, target: u16) {
        while self.nblocks > target {
            self.emit(OP_POP_FINALLY, 0);
            self.nblocks -= 1;
        }
    }

    fn fixup_jumps(&mut self) {
        for j in 0..self.n_jumps {
            let off = self.jumps[j].bc_off as usize;
            let tgt = self.jumps[j].target;
            if off + 2 < MAX_CODE_BYTES {
                self.bc[off] = (tgt & 0xFF) as u8;
                self.bc[off + 1] = ((tgt >> 8) & 0xFF) as u8;
            }
        }
        self.n_jumps = 0;
    }

    /* ================================================================
     * Statement / expression compilation
     * ================================================================ */

    unsafe fn compile_stmts(&mut self, node: *mut u8) {
        if node.is_null() { return; }
        let kind = unsafe { kind_of(node) };
        if kind == AstKind::TupleNode {
            let t = node as *const TupleNode;
            for i in 0..unsafe { (*t).n } as usize {
                self.compile_stmt(unsafe { *(*t).elts.add(i) });
            }
        } else {
            self.compile_stmt(node);
        }
    }

    unsafe fn compile_stmt(&mut self, node: *mut u8) {
        if node.is_null() { return; }
        let kind = unsafe { kind_of(node) };
        match kind {
            AstKind::ExprStmt => {
                let e = node as *const ExprStmtNode;
                self.compile_expr((*e).expr);
                self.emit(OP_POP_TOP, 0);
            }
            AstKind::Assign => {
                let a = node as *const AssignNode;
                self.compile_expr((*a).value);
                /* `a = b = v` evaluates v once and stores it into every target.
                 * The store opcodes pop their operand, so every target but the
                 * last needs a duplicate first — without it the second
                 * STORE_NAME popped an already-empty stack. */
                let n = (*a).ntargets as usize;
                for i in (0..n).rev() {
                    if i > 0 { self.emit(OP_DUP_TOP, 0); }
                    self.compile_store(unsafe { *(*a).targets.add(i) });
                }
            }
            AstKind::AugAssign => {
                let a = node as *const AugAssignNode;
                self.compile_expr((*a).target);
                self.compile_expr((*a).value);
                let op = aug_bc_op((*a).op);
                self.emit(op, 0);
                self.compile_store((*a).target);
            }
            AstKind::Return => {
                let r = node as *const ReturnNode;
                if (*r).value.is_null() { self.emit(OP_LOAD_CONST, 0); } else { self.compile_expr((*r).value); }
                self.emit(OP_RETURN_VALUE, 0);
            }
            AstKind::Raise => {
                let r = node as *const RaiseNode;
                if (*r).exc.is_null() { self.emit(OP_RAISE_VARARGS, 0); }
                else { self.compile_expr((*r).exc); self.emit(OP_RAISE_VARARGS, 1); }
            }
            AstKind::Assert => {
                let an = node as *const AssertNode;
                self.compile_expr((*an).test);
                /* Only a failed check builds and raises AssertionError. The
                 * message expression must therefore live *after* the jump:
                 * in CPython `assert x, side_effect()` does not run
                 * side_effect() when x is true, and the interpreter has to
                 * match that or the message would be evaluated on every pass. */
                let jump_ok = self.emit_placeholder_jump(OP_POP_JUMP_IF_TRUE);
                let nm: &[u8] = b"AssertionError";
                self.add_name(nm.as_ptr(), nm.len() as u16);
                let idx = self.name_index(nm.as_ptr());
                if self.in_function { self.emit(OP_LOAD_GLOBAL, idx); }
                else { self.emit(OP_LOAD_NAME, idx); }
                if !(*an).msg.is_null() {
                    self.compile_expr((*an).msg);
                    self.emit(OP_CALL_FUNCTION, 1);
                } else {
                    self.emit(OP_CALL_FUNCTION, 0);
                }
                self.emit(OP_RAISE_VARARGS, 1);
                let end = self.pc();
                self.backpatch(jump_ok, end);
            }
            AstKind::Pass => {}
            AstKind::Break => { self.emit_break(); }
            AstKind::Continue => { self.emit_continue(); }
            AstKind::Global | AstKind::Nonlocal => {}
            AstKind::Delete => {
                let d = node as *const DeleteNode;
                for i in 0..(*d).n as usize { self.compile_delete(unsafe { *(*d).targets.add(i) }); }
            }
            AstKind::FunctionDef => {
                let fd = node as *const FunctionDefNode;
                /* `def` used to emit `LOAD_CONST 0` (None) + MAKE_FUNCTION, so
                 * the "function" carried no code at all and calling it fell
                 * into a frame with a NULL code pointer. The body is compiled
                 * into a nested code object and shipped as a constant. */
                if unsafe { (*fd).is_async } != 0 {
                    /* async def needs a coroutine object; refuse loudly instead
                     * of making a plain function that ignores `await`. */
                    self.had_error = true;
                }
                /* Default parameter values are evaluated here, in the frame that runs
                 * the `def` — once per definition, exactly as CPython does. They
                 * are pushed before the code object so MAKE_FUNCTION finds them
                 * under it (stack: [d0 .. dn-1, code]); its argument says how
                 * many there are. */
                let ndef = unsafe { (*fd).ndefaults } as usize;
                if unsafe { (*fd).sig_error } != 0 { self.bad_signature = true; }
                for i in 0..ndef {
                    let de = unsafe { *(*fd).defaults.add(i) };
                    if de.is_null() { self.had_error = true; continue; }
                    self.compile_expr(de);
                }
                let konst = self.compile_function_body(fd);
                let idx = self.add_const(konst);
                self.emit(OP_LOAD_CONST, idx);
                self.emit(OP_MAKE_FUNCTION, ndef as u16);
                let target = self.mk_id_ptr(unsafe { (*fd).name }, unsafe { (*fd).name_len });
                self.compile_store(target);
            }
            AstKind::ClassDef => {
                let cd = node as *const ClassDefNode;
                /* Body → nested code object, executed by OP_BUILD_CLASS in a
                 * fresh namespace; its bindings become the class dict. */
                let body = self.compile_class_body(cd);
                let bidx = self.add_const(body);
                self.emit(OP_LOAD_BUILD_CLASS, 0);
                self.emit(OP_LOAD_CONST, bidx);
                /* The class name used to be `LOAD_CONST 0` — constant #0, i.e.
                 * whatever literal happened to be first in the module. Every
                 * class was named after the wrong string (usually None), which
                 * showed up in AttributeError messages ("'object' object has no
                 * attribute") and in exception naming. Intern the real one. */
                let nidx = self.add_const(ConstVal::Str((*cd).name, (*cd).name_len));
                self.emit(OP_LOAD_CONST, nidx);
                for i in 0..(*cd).nbases as usize { self.compile_expr(unsafe { *(*cd).bases.add(i) }); }
                self.emit(OP_BUILD_CLASS, (*cd).nbases as u16);
                let target = self.mk_id_ptr((*cd).name, (*cd).name_len);
                self.compile_store(target);
            }
            AstKind::Import => {
                let im = node as *const ImportNode;
                for i in 0..(*im).n as usize {
                    let module = unsafe { *(*im).names.add(i) };
                    let mod_len = unsafe { *(*im).name_lens.add(i) };
                    self.add_name(module, mod_len);
                    let idx = self.name_index(module);
                    self.emit(OP_IMPORT_NAME, idx);
                    let as_name = unsafe { *(*im).as_names.add(i) };
                    let as_len = unsafe { *(*im).as_lens.add(i) };
                    let store_name = if !as_name.is_null() { as_name } else { module };
                    let store_len = if !as_name.is_null() { as_len } else { mod_len };
                    let t = self.mk_id_ptr(store_name, store_len);
                    self.compile_store(t);
                }
            }
            AstKind::ImportFrom => {
                let im = node as *const ImportFromNode;
                self.emit(OP_LOAD_CONST, 0);
                for i in 0..(*im).n as usize {
                    let n = unsafe { *(*im).names.add(i) };
                    let nl = unsafe { *(*im).name_lens.add(i) };
                    self.add_name(n, nl);
                }
                self.emit(OP_IMPORT_NAME, 0);
                for i in 0..(*im).n as usize {
                    let n = unsafe { *(*im).names.add(i) };
                    let idx = self.name_index(n);
                    self.emit(OP_LOAD_ATTR, idx);
                    let t = self.mk_id_ptr(n, unsafe { *(*im).name_lens.add(i) });
                    self.compile_store(t);
                }
            }
            AstKind::If => {
                let i = node as *const IfNode;
                self.compile_expr((*i).cond);
                let jump_false = self.emit_placeholder_jump(OP_POP_JUMP_IF_FALSE);
                for j in 0..(*i).nbody as usize { self.compile_stmt(unsafe { *(*i).body.add(j) }); }
                let jump_end = if (*i).nor > 0 { self.emit_placeholder_jump(OP_JUMP_ABSOLUTE) } else { 0xFFFF };
                let false_target = self.pc();
                self.backpatch(jump_false, false_target);
                for j in 0..(*i).nor as usize { self.compile_stmt(unsafe { *(*i).orelse.add(j) }); }
                let end = self.pc();
                if jump_end != 0xFFFF { self.backpatch(jump_end, end); }
            }
            AstKind::While => {
                let w = node as *const WhileNode;
                let loop_start = self.pc();
                let li = self.push_loop(loop_start, false);
                self.compile_expr((*w).cond);
                let jump_false = self.emit_placeholder_jump(OP_POP_JUMP_IF_FALSE);
                for j in 0..(*w).nbody as usize { self.compile_stmt(unsafe { *(*w).body.add(j) }); }
                self.emit(OP_JUMP_ABSOLUTE, loop_start);
                let end = self.pc();
                self.backpatch(jump_false, end);
                for j in 0..(*w).nor as usize { self.compile_stmt(unsafe { *(*w).orelse.add(j) }); }
                /* `break` leaves the loop *and* skips the else clause. */
                self.end_loop(li);
            }
            AstKind::For => {
                let f = node as *const ForNode;
                self.compile_expr((*f).iter);
                let loop_start = self.pc();
                let li = self.push_loop(loop_start, true);
                /* LOAD_NEXT advances the cursor on top of the stack and jumps
                 * straight to the exit label when the sequence is exhausted —
                 * its argument *is* the jump target (CPython's FOR_ITER).
                 * A separate POP_JUMP_IF_NONE could not work here: that opcode
                 * pops its operand, so the value it tested was gone by the time
                 * STORE ran and the loop variable ended up holding the cursor. */
                let jump_no_next = self.emit_placeholder_jump(OP_LOAD_NEXT);
                self.compile_store((*f).target);
                for j in 0..(*f).nbody as usize { self.compile_stmt(unsafe { *(*f).body.add(j) }); }
                self.emit(OP_JUMP_ABSOLUTE, loop_start);
                let end = self.pc();
                self.backpatch(jump_no_next, end);
                /* Exhausted: drop the iterator cursor, then run the else clause. */
                self.emit(OP_POP_TOP, 0);
                for j in 0..(*f).nor as usize { self.compile_stmt(unsafe { *(*f).orelse.add(j) }); }
                self.end_loop(li);
            }
            AstKind::Try => { self.compile_try(node); }
            AstKind::With => {
                let w = node as *const WithNode;
                for i in 0..(*w).nitems as usize {
                    let it_ptr = unsafe { (*w).items.add(i) };
                    self.compile_expr(unsafe { (*it_ptr).expr });
                    self.emit(OP_CALL_FUNCTION, 0);
                    let var_ptr = unsafe { (*it_ptr).var };
                    if !var_ptr.is_null() { self.compile_store(var_ptr); }
                    else { self.emit(OP_POP_TOP, 0); }
                }
                for j in 0..(*w).nbody as usize { self.compile_stmt(unsafe { *(*w).body.add(j) }); }
            }
            _ => {}
        }
    }

    /// `try / except [as e] / else / finally`.
    ///
    /// This statement had no working form at all. The old arm emitted
    /// `SETUP_FINALLY` backpatched to the `POP_FINALLY` that followed the body
    /// (i.e. "the handler is here"), then emitted every `except` body inline,
    /// so even a VM that treated the setup as a no-op would have run all
    /// clauses unconditionally. The VM in fact had no case for either opcode,
    /// so the first `try:` in any program died with rc = -2 ("unknown opcode").
    ///
    /// Emitted shape (`E` = except table, `F` = finally handler):
    ///
    /// ```text
    ///     SETUP_FINALLY F          ; outer guard, only with `finally:`
    ///     SETUP_FINALLY E          ; only with `except:` / `else:`
    ///     <body>
    ///     POP_FINALLY              ; normal: forget the handler
    ///     JUMP else
    /// E:  DUP_TOP <type> EXCEPT_MATCH POP_JUMP_IF_FALSE next
    ///     STORE e | POP_TOP
    ///     <handler body>
    ///     JUMP after
    ///     ...                      ; next clause
    ///     RAISE_VARARGS 1          ; nothing matched -> re-raise
    /// else: <orelse>
    /// after:
    ///     POP_FINALLY              ; outer guard, normal path
    ///     <finally> JUMP end
    /// F:  <finally> RAISE_VARARGS 1
    /// end:
    /// ```
    ///
    /// The finally body is emitted twice (normal path and handler path) rather
    /// than remembered in a second block kind; `return` inside a `try` still
    /// skips `finally` — that needs a return-unwind path the VM does not have.
    unsafe fn compile_try(&mut self, node: *mut u8) {
        let t = node as *const TryNode;
        let nexcepts = (*t).nexcepts as usize;
        let nfin = (*t).nfin as usize;
        let base = self.nblocks;

        if nexcepts > 16 { self.had_error = true; }

        let fin_setup = if nfin > 0 {
            if self.nblocks < MAX_BLOCKS as u16 { self.block_kinds[self.nblocks as usize] = BLOCK_FINALLY; }
            self.nblocks += 1;
            Some(self.emit_placeholder_jump(OP_SETUP_FINALLY))
        } else { None };
        let mut except_setup: Option<u16> = None;
        let mut else_jump: Option<u16> = None;
        let mut handled = [0u16; 16];
        let mut n_handled = 0usize;

        if nexcepts > 0 {
            if self.nblocks < MAX_BLOCKS as u16 { self.block_kinds[self.nblocks as usize] = BLOCK_EXCEPT; }
            self.nblocks += 1;
            /* A distinct opcode from the finally guard above: the VM has to
             * know that a `return` may drop this block instead of running it
             * (see vm_return_unwind). */
            except_setup = Some(self.emit_placeholder_jump(OP_SETUP_EXCEPT));
        }
        for j in 0..(*t).nbody as usize { self.compile_stmt(*(*t).body.add(j)); }

        if nexcepts > 0 {
            self.emit(OP_POP_FINALLY, 0);
            self.nblocks -= 1;
            else_jump = Some(self.emit_placeholder_jump(OP_JUMP_ABSOLUTE));
            let handler = self.pc();
            self.backpatch(except_setup.unwrap(), handler);
            /* Handler entry: the VM pushed the exception object. */
            for j in 0..nexcepts {
                let c = (*t).excepts.add(j);
                let type_ptr = (*c).exc_type;
                if !type_ptr.is_null() {
                    /* EXCEPT_MATCH only consumes the class, so the exception
                     * stays on the stack for the *next* clause to test. */
                    self.compile_expr(type_ptr);
                    self.emit(OP_EXCEPT_MATCH, 0);
                    let miss = self.emit_placeholder_jump(OP_POP_JUMP_IF_FALSE);
                    let as_name = (*c).as_name;
                    if as_name.is_null() {
                        self.emit(OP_POP_TOP, 0);
                    } else {
                        let target = self.mk_id_ptr(as_name, (*c).as_len);
                        self.compile_store(target);
                    }
                    for k in 0..(*c).nbody as usize { self.compile_stmt(*(*c).body.add(k)); }
                    if n_handled < handled.len() {
                        handled[n_handled] = self.emit_placeholder_jump(OP_JUMP_ABSOLUTE);
                        n_handled += 1;
                    }
                    let next = self.pc();
                    self.backpatch(miss, next);
                } else {
                    /* Bare `except:` — matches anything, so later clauses are
                     * dead code exactly as in CPython. */
                    self.emit(OP_POP_TOP, 0);
                    for k in 0..(*c).nbody as usize { self.compile_stmt(*(*c).body.add(k)); }
                    if n_handled < handled.len() {
                        handled[n_handled] = self.emit_placeholder_jump(OP_JUMP_ABSOLUTE);
                        n_handled += 1;
                    }
                }
            }
            /* Fell through every clause: the exception is still on the stack. */
            self.emit(OP_RAISE_VARARGS, 1);
        }

        let else_label = self.pc();
        if let Some(j) = else_jump { self.backpatch(j, else_label); }
        for j in 0..(*t).nor as usize { self.compile_stmt(*(*t).orelse.add(j)); }
        let after = self.pc();
        for i in 0..n_handled { self.backpatch(handled[i], after); }

        if nfin > 0 {
            self.emit(OP_POP_FINALLY, 0);          /* outer guard, normal path */
            self.nblocks -= 1;
            for j in 0..nfin { self.compile_stmt(*(*t).finally.add(j)); }
            let end_jump = self.emit_placeholder_jump(OP_JUMP_ABSOLUTE);
            let fin_label = self.pc();
            self.backpatch(fin_setup.unwrap(), fin_label);
            for j in 0..nfin { self.compile_stmt(*(*t).finally.add(j)); }
            self.emit(OP_RERAISE, 0);              /* resume return / re-raise */
            let end = self.pc();
            self.backpatch(end_jump, end);
        }
        self.nblocks = base;
    }

    unsafe fn compile_expr(&mut self, node: *mut u8) {
        if node.is_null() { self.emit(OP_LOAD_CONST, 0); return; }
        let kind = unsafe { kind_of(node) };
        match kind {
            AstKind::Int => {
                let n = node as *const IntNode;
                let idx = self.add_const(ConstVal::Int((*n).value));
                self.emit(OP_LOAD_CONST, idx);
            }
            AstKind::Float => {
                let n = node as *const FloatNode;
                let idx = self.add_const(ConstVal::Float((*n).value));
                self.emit(OP_LOAD_CONST, idx);
            }
            AstKind::Str => {
                let n = node as *const StrNode;
                let idx = self.add_const(ConstVal::Str((*n).data, (*n).len));
                self.emit(OP_LOAD_CONST, idx);
            }
            AstKind::Bool => {
                let b = node as *const BoolNode;
                let idx = self.add_const(ConstVal::Bool((*b).value != 0));
                self.emit(OP_LOAD_CONST, idx);
            }
            AstKind::NoneVal => {
                let idx = self.add_const(ConstVal::None);
                self.emit(OP_LOAD_CONST, idx);
            }
            AstKind::Identifier => {
                let id = node as *const IdentifierNode;
                let name = (*id).name;
                self.add_name(name, (*id).len);
                if self.is_global(name, (*id).len) { self.emit(OP_LOAD_GLOBAL, self.name_index(name)); }
                else if self.is_nonlocal(name, (*id).len) {
                    /* `nonlocal x` — the binding lives in an enclosing function,
                     * so it is a free variable by definition. */
                    self.register_free(name, (*id).len);
                    self.emit(OP_LOAD_DEREF, self.name_index(name));
                }
                else if let Some(idx) = self.find_varname(name, (*id).len) {
                    self.emit(OP_LOAD_FAST, idx);
                } else if self.enclosing_has(name, (*id).len) {
                    /* Bound in an enclosing function → co_freevars. Before this
                     * a nested `def` reading an outer local compiled to
                     * LOAD_GLOBAL and raised NameError at run time. */
                    self.register_free(name, (*id).len);
                    self.emit(OP_LOAD_DEREF, self.name_index(name));
                } else if self.in_function {
                    /* Not bound in this function → globals dict, then builtins.
                     * LOAD_NAME would have been silently "correct" only as long
                     * as locals were never consulted by name. */
                    self.emit(OP_LOAD_GLOBAL, self.name_index(name));
                } else {
                    self.emit(OP_LOAD_NAME, self.name_index(name));
                }
            }
            AstKind::BinOp => {
                let b = node as *const BinOpNode;
                self.compile_expr((*b).left);
                self.compile_expr((*b).right);
                self.emit(bin_bc_op((*b).op), 0);
            }
            AstKind::UnaryOp => {
                let u = node as *const UnaryOpNode;
                self.compile_expr((*u).operand);
                self.emit(unary_bc_op((*u).op), 0);
            }
            AstKind::Compare => {
                let c = node as *const CompareNode;
                self.compile_expr((*c).left);
                self.compile_expr((*c).right);
                self.emit(cmp_bc_op((*c).op), 0);
            }
            /* `a < b < c` is `a < b and b < c`, with `b` evaluated once.
             *
             * Stack shape, for every comparison but the last:
             *   [left]  compile right          -> [left, right]
             *           DUP_TOP, ROT_THREE      -> [right, left, right]
             *           COMPARE                 -> [right, result]
             *           JUMP_IF_FALSE_OR_POP    -> (false) [right, False] to the pad
             *                                   -> (true)  [right] = the next left
             * The last comparison leaves one extra operand behind, which is
             * popped on the all-true path. A false exit lands on a shared pad
             * that drops the leftover operand (`ROT_TWO`, `POP_TOP`), so every
             * exit leaves exactly one value — the chain's result. */
            AstKind::CompareChain => {
                let c = node as *const CompareChainNode;
                let n = (*c).n as usize;
                let ops = (*c).ops;
                let operands = (*c).operands;
                self.compile_expr(unsafe { *operands });
                let mut false_jumps = [0u16; 8];
                for i in 0..n {
                    self.compile_expr(unsafe { *operands.add(i + 1) });
                    self.emit(OP_DUP_TOP, 0);
                    self.emit(OP_ROT_THREE, 0);
                    let op = unsafe { *ops.add(i) };
                    self.emit(cmp_bc_op(op_from_u8(op)), 0);
                    false_jumps[i] = self.emit_placeholder_jump(OP_JUMP_IF_FALSE_OR_POP);
                }
                self.emit(OP_POP_TOP, 0); /* the last right operand */
                let t = self.add_const(ConstVal::Bool(true));
                self.emit(OP_LOAD_CONST, t);
                let end_jump = self.emit_placeholder_jump(OP_JUMP_ABSOLUTE);
                let pad = self.pc();
                for i in 0..n {
                    self.backpatch(false_jumps[i], pad);
                }
                self.emit(OP_ROT_TWO, 0);
                self.emit(OP_POP_TOP, 0);
                let end = self.pc();
                self.backpatch(end_jump, end);
            }
            /* `x[a:b]` / `x[a:b:c]`: push the object, then the parts that were
             * spelled, then OP_LOAD_SLICE (arg = which ones they are).
             *
             * This arm pushes the parts *and* the result, because a Slice node
             * is always the `slice` child of a Subscript and is compiled right
             * on top of the object. The enclosing Subscript arm then decides
             * between OP_LOAD_SLICE (load) and the store / delete opcodes,
             * which keep their old shape here — slice *assignment* is still not
             * supported, and that is a separate gap from reading slices. */
            AstKind::Slice => {
                let s = node as *const SliceNode;
                let mask = (*s).mask;
                self.compile_expr((*s).value);
                if mask & SLICE_LOWER != 0 { self.compile_expr((*s).lower); }
                if mask & SLICE_UPPER != 0 { self.compile_expr((*s).upper); }
                if mask & SLICE_STEP != 0 { self.compile_expr((*s).step); }
                self.emit(OP_LOAD_SLICE, mask);
            }
            AstKind::BoolOp => {
                let b = node as *const BoolOpNode;
                let op = (*b).op;
                for i in 0..(*b).n as usize {
                    self.compile_expr(unsafe { *(*b).values.add(i) });
                    if i + 1 < (*b).n as usize {
                        self.emit(OP_DUP_TOP, 0);
                        let jump = self.emit_placeholder_jump(if op == BoolOpKind::Or { OP_POP_JUMP_IF_TRUE } else { OP_POP_JUMP_IF_FALSE });
                        self.emit(OP_POP_TOP, 0);
                        self.backpatch(jump, self.pc());
                    }
                }
            }
            /* `a if cond else b`. The parser encodes it as an IfNode whose
             * body/orelse slots hold *expressions*, so this arm must leave
             * exactly one value on the stack. It used to fall into the `_ => {}`
             * catch-all and emit nothing at all: `print(x if c else y)` printed
             * nothing and `z = a if c else b` left z unbound, with no error to
             * point at the statement. */
            AstKind::If => {
                let i = node as *const IfNode;
                self.compile_expr((*i).cond);
                let jump_false = self.emit_placeholder_jump(OP_POP_JUMP_IF_FALSE);
                if (*i).nbody > 0 {
                    self.compile_expr(unsafe { *(*i).body });
                } else {
                    let idx = self.add_const(ConstVal::None);
                    self.emit(OP_LOAD_CONST, idx);
                }
                let jump_end = self.emit_placeholder_jump(OP_JUMP_ABSOLUTE);
                let false_at = self.pc();
                self.backpatch(jump_false, false_at);
                if (*i).nor > 0 {
                    self.compile_expr(unsafe { *(*i).orelse });
                } else {
                    let idx = self.add_const(ConstVal::None);
                    self.emit(OP_LOAD_CONST, idx);
                }
                let end = self.pc();
                self.backpatch(jump_end, end);
            }
            AstKind::Call => {
                let c = node as *const CallNode;
                self.compile_expr((*c).func);
                let npos = (*c).nargs;
                let nkw = (*c).nkw;
                let kinds = (*c).kinds;
                /* Does any argument need run-time expansion? `*` / `**` make the
                 * argument count unknown at compile time, so those calls build a
                 * list and a dict on the stack and go through CALL_FUNCTION_EX
                 * instead of the counted opcodes. */
                let mut has_star = false;
                for i in 0..npos as usize {
                    if !kinds.is_null() && unsafe { *kinds.add(i) } != 0 { has_star = true; }
                }
                for k in 0..nkw as usize {
                    if !kinds.is_null() && unsafe { *kinds.add(CALL_ARG_MAX as usize + k) } == 3 { has_star = true; }
                }
                if has_star {
                    /* Positional side: start from an empty list, then extend it
                     * with each plain run (BUILD_LIST n) or with each `*expr`. */
                    self.emit(OP_BUILD_LIST, 0);
                    let mut i = 0usize;
                    while i < npos as usize {
                        if unsafe { *kinds.add(i) } == 1 {
                            self.compile_expr(unsafe { *(*c).args.add(i) });
                            self.emit(OP_LIST_EXTEND, 0);
                            i += 1;
                        } else {
                            let start = i;
                            while i < npos as usize && unsafe { *kinds.add(i) } == 0 {
                                self.compile_expr(unsafe { *(*c).args.add(i) });
                                i += 1;
                            }
                            self.emit(OP_BUILD_LIST, (i - start) as u16);
                            self.emit(OP_LIST_EXTEND, 0);
                        }
                    }
                    /* Keyword side: the same shape with dicts. A run of
                     * `name=value` pairs becomes one BUILD_DICT that is then
                     * merged, so insertion order matches the source. */
                    if nkw == 0 {
                        let idx = self.add_const(ConstVal::None);
                        self.emit(OP_LOAD_CONST, idx);
                    } else {
                        self.emit(OP_BUILD_DICT, 0);
                        let mut k = 0usize;
                        while k < nkw as usize {
                            if unsafe { *kinds.add(CALL_ARG_MAX as usize + k) } == 3 {
                                self.compile_expr(unsafe { *(*c).kwvals.add(k) });
                                self.emit(OP_DICT_MERGE, 0);
                                k += 1;
                            } else {
                                let start = k;
                                while k < nkw as usize && unsafe { *kinds.add(CALL_ARG_MAX as usize + k) } == 2 {
                                    let np = unsafe { *(*c).kwnames.add(k) };
                                    let nl = unsafe { *(*c).kwlens.add(k) };
                                    let idx = self.add_const(ConstVal::Str(np, nl));
                                    self.emit(OP_LOAD_CONST, idx);
                                    self.compile_expr(unsafe { *(*c).kwvals.add(k) });
                                    k += 1;
                                }
                                self.emit(OP_BUILD_DICT, (k - start) as u16);
                                self.emit(OP_DICT_MERGE, 0);
                            }
                        }
                    }
                    self.emit(OP_CALL_FUNCTION_EX, 0);
                } else {
                    /* positional values first, then the keyword values */
                    for i in 0..npos as usize { self.compile_expr(unsafe { *(*c).args.add(i) }); }
                    for k in 0..nkw as usize { self.compile_expr(unsafe { *(*c).kwvals.add(k) }); }
                    if nkw == 0 {
                        self.emit(OP_CALL_FUNCTION, npos);
                    } else {
                        /* one name string per keyword, on top of the values; the
                         * VM pops them before it pops the values */
                        for k in 0..nkw as usize {
                            let np = unsafe { *(*c).kwnames.add(k) };
                            let nl = unsafe { *(*c).kwlens.add(k) };
                            let idx = self.add_const(ConstVal::Str(np, nl));
                            self.emit(OP_LOAD_CONST, idx);
                        }
                        self.emit(OP_CALL_FUNCTION_KW, (npos & 0xFF) | ((nkw & 0xFF) << 8));
                    }
                }
            }
            AstKind::Attribute => {
                let a = node as *const AttributeNode;
                self.compile_expr((*a).value);
                /* Intern the attribute name before asking for its index. The
                 * module pass fills the names table from collect_scopes(), but a
                 * function body is compiled by its own Compiler that only runs
                 * collect_decls/collect_locals — no name collection at all — so
                 * name_index() missed and returned 0, and `obj.attr` inside a
                 * function (including every `self.x`, and `lst.append`) read
                 * whatever name happened to be entry 0. */
                self.add_name((*a).attr, (*a).attr_len);
                self.emit(OP_LOAD_ATTR, self.name_index((*a).attr));
            }
            AstKind::Subscript => {
                let s = node as *const SubscriptNode;
                self.compile_expr((*s).value);
                self.compile_expr((*s).slice);
                /* A slice child already turned itself into OP_LOAD_SLICE; a
                 * plain index still needs the subscript opcode. Emitting both
                 * would take the freshly sliced list/str as the *key* of the
                 * enclosing object — `l[1:3]` then raised TypeError instead of
                 * returning a list. */
                if kind_of((*s).slice) == AstKind::Slice {
                    /* The slice child already emitted its OP_LOAD_SLICE, which
                     * consumes the object and the parts and leaves the result:
                     * emit nothing more. Emitting LOAD_SUBSCR as well would
                     * take the freshly sliced value as the key of the enclosing
                     * object — `l[1:3]` raised TypeError instead of returning
                     * a list. */
                } else {
                    self.emit(OP_LOAD_SUBSCR, 0);
                }
            }
            AstKind::TupleNode | AstKind::ListNode => {
                let t = node as *const TupleNode;
                let n = (*t).n as usize;
                let mut has_star = false;
                for i in 0..n {
                    let e = unsafe { *(*t).elts.add(i) };
                    if !e.is_null() && unsafe { kind_of(e) } == AstKind::Starred { has_star = true; break; }
                }
                if !has_star {
                    for i in 0..n { self.compile_expr(unsafe { *(*t).elts.add(i) }); }
                    let build = if kind == AstKind::ListNode { OP_BUILD_LIST } else { OP_BUILD_TUPLE };
                    self.emit(build, (*t).n);
                } else {
                    /* `[*a, 1]` / `(*a, 1)`: how many elements the star
                     * contributes is only known at run time, so build an empty
                     * list and extend it — the same two-step the call site uses.
                     * Before this the star produced no element at all and the
                     * literal silently came out short. */
                    self.emit(OP_BUILD_LIST, 0);
                    let mut i = 0usize;
                    while i < n {
                        let e = unsafe { *(*t).elts.add(i) };
                        if !e.is_null() && unsafe { kind_of(e) } == AstKind::Starred {
                            let s = e as *const StarredNode;
                            self.compile_expr(unsafe { (*s).operand });
                            self.emit(OP_LIST_EXTEND, 0);
                            i += 1;
                        } else {
                            let start = i;
                            while i < n {
                                let x = unsafe { *(*t).elts.add(i) };
                                if x.is_null() || unsafe { kind_of(x) } == AstKind::Starred { break; }
                                i += 1;
                            }
                            for j in start..i { self.compile_expr(unsafe { *(*t).elts.add(j) }); }
                            self.emit(OP_BUILD_LIST, (i - start) as u16);
                            self.emit(OP_LIST_EXTEND, 0);
                        }
                    }
                    if kind == AstKind::TupleNode { self.emit(OP_LIST_TO_TUPLE, 0); }
                }
            }
            AstKind::DictNode => {
                let d = node as *const DictNode;
                let n = (*d).n as usize;
                let mut has_star = false;
                for i in 0..n {
                    let k = unsafe { *(*d).keys.add(i) };
                    if !k.is_null() && unsafe { kind_of(k) } == AstKind::Starred { has_star = true; break; }
                }
                if !has_star {
                    for i in 0..n {
                        self.compile_expr(unsafe { *(*d).keys.add(i) });
                        self.compile_expr(unsafe { *(*d).values.add(i) });
                    }
                    self.emit(OP_BUILD_DICT, (*d).n);
                } else {
                    /* `{**a, 'b': 1}`: merge each mapping into the dict being
                     * built. The key of a `**` entry is the Starred wrapper and
                     * its value slot is null. */
                    self.emit(OP_BUILD_DICT, 0);
                    let mut i = 0usize;
                    while i < n {
                        let k = unsafe { *(*d).keys.add(i) };
                        if !k.is_null() && unsafe { kind_of(k) } == AstKind::Starred {
                            let s = k as *const StarredNode;
                            self.compile_expr(unsafe { (*s).operand });
                            self.emit(OP_DICT_UPDATE, 0);
                            i += 1;
                        } else {
                            let start = i;
                            while i < n {
                                let x = unsafe { *(*d).keys.add(i) };
                                if x.is_null() || unsafe { kind_of(x) } == AstKind::Starred { break; }
                                i += 1;
                            }
                            for j in start..i {
                                self.compile_expr(unsafe { *(*d).keys.add(j) });
                                self.compile_expr(unsafe { *(*d).values.add(j) });
                            }
                            self.emit(OP_BUILD_DICT, (i - start) as u16);
                            self.emit(OP_DICT_UPDATE, 0);
                        }
                    }
                }
            }
            AstKind::SetNode => {
                let s = node as *const SetNode;
                let n = (*s).n as usize;
                let mut has_star = false;
                for i in 0..n {
                    let e = unsafe { *(*s).elts.add(i) };
                    if !e.is_null() && unsafe { kind_of(e) } == AstKind::Starred { has_star = true; break; }
                }
                if !has_star {
                    for i in 0..n { self.compile_expr(unsafe { *(*s).elts.add(i) }); }
                    self.emit(OP_BUILD_SET, (*s).n);
                } else {
                    self.emit(OP_BUILD_SET, 0);
                    let mut i = 0usize;
                    while i < n {
                        let e = unsafe { *(*s).elts.add(i) };
                        if !e.is_null() && unsafe { kind_of(e) } == AstKind::Starred {
                            let st = e as *const StarredNode;
                            self.compile_expr(unsafe { (*st).operand });
                            self.emit(OP_SET_EXTEND, 0);
                            i += 1;
                        } else {
                            let start = i;
                            while i < n {
                                let x = unsafe { *(*s).elts.add(i) };
                                if x.is_null() || unsafe { kind_of(x) } == AstKind::Starred { break; }
                                i += 1;
                            }
                            for j in start..i { self.compile_expr(unsafe { *(*s).elts.add(j) }); }
                            self.emit(OP_BUILD_SET, (i - start) as u16);
                            self.emit(OP_SET_EXTEND, 0);
                        }
                    }
                }
            }
            /* A Starred node is only ever produced inside a literal or a call
             * argument list; both unwrap it. Reaching here means a bare `*x`
             * expression — compile the operand so it does not vanish. */
            AstKind::Starred => {
                let s = node as *const StarredNode;
                self.compile_expr(unsafe { (*s).operand });
            }
            AstKind::Comp => { self.compile_comp(node); }
            /* `lambda a, b=1: a + b` is an expression: it leaves the function
             * object on the stack, so `f = lambda ...` / `sorted(key=lambda ...)`
             * both work. Defaults are evaluated here, in the defining frame, and
             * shipped under the code object for MAKE_FUNCTION — exactly the
             * shape the `def` branch uses. */
            AstKind::Lambda => {
                let lm = node as *const LambdaNode;
                let ndef = unsafe { (*lm).ndefaults } as usize;
                if unsafe { (*lm).sig_error } != 0 { self.bad_signature = true; }
                for i in 0..ndef {
                    let de = unsafe { *(*lm).defaults.add(i) };
                    if de.is_null() { self.had_error = true; continue; }
                    self.compile_expr(de);
                }
                let konst = self.compile_lambda_body(lm);
                let idx = self.add_const(konst);
                self.emit(OP_LOAD_CONST, idx);
                self.emit(OP_MAKE_FUNCTION, ndef as u16);
            }
            _ => {}
        }
    }

    /// `[e for t in it if c ...]` plus its set / dict spellings.
    ///
    /// Emitted shape (one clause, list form):
    ///
    /// ```text
    ///     BUILD_LIST 0            ; acc
    ///     <iter>                  ; cursor
    /// L:  LOAD_NEXT E
    ///     <store target>
    ///     <cond> POP_JUMP_IF_FALSE L
    ///     <elt> LIST_COMP_APPEND n
    ///     JUMP_ABSOLUTE L
    /// E:  POP_TOP                 ; drop the exhausted cursor
    /// ```
    ///
    /// The append operand is the clause count: once the element is popped the
    /// accumulator sits exactly that many slots below the top (one live cursor
    /// per clause), which is also what makes a comprehension nested inside
    /// another one — or inside a second clause — work without a second opcode.
    unsafe fn compile_comp(&mut self, node: *mut u8) {
        let c = node as *const CompNode;
        let build = match (*c).form {
            1 => OP_BUILD_SET,
            2 => OP_BUILD_DICT,
            _ => OP_BUILD_LIST,
        };
        self.emit(build, 0);
        self.compile_comp_clause(c, 0);
    }

    unsafe fn compile_comp_clause(&mut self, c: *const CompNode, i: usize) {
        let nc = (*c).nclauses as usize;
        if i >= nc { self.had_error = true; return; }
        self.compile_expr(unsafe { *(*c).iters.add(i) });
        let loop_start = self.pc();
        /* LOAD_NEXT's operand is the exit label: it jumps there (pushing
         * nothing) once the cursor is exhausted. */
        let jump_end = self.emit_placeholder_jump(OP_LOAD_NEXT);
        self.compile_store(unsafe { *(*c).targets.add(i) });
        let ni = unsafe { *(*c).nifs.add(i) } as usize;
        let base = unsafe { *(*c).ifs.add(i) };
        for k in 0..ni {
            self.compile_expr(unsafe { *base.add(k) });
            /* A false condition only skips this element: jump back to the
             * LOAD_NEXT, which still has the cursor on top of the stack. */
            let skip = self.emit_placeholder_jump(OP_POP_JUMP_IF_FALSE);
            self.backpatch(skip, loop_start);
        }
        if i + 1 < nc {
            self.compile_comp_clause(c, i + 1);
        } else if (*c).form == 2 {
            self.compile_expr(unsafe { (*c).key });
            self.compile_expr(unsafe { (*c).elt });
            self.emit(OP_DICT_COMP_SET, nc as u16);
        } else {
            self.compile_expr(unsafe { (*c).elt });
            let op = if (*c).form == 1 { OP_SET_COMP_ADD } else { OP_LIST_COMP_APPEND };
            self.emit(op, nc as u16);
        }
        self.emit(OP_JUMP_ABSOLUTE, loop_start);
        let end = self.pc();
        self.backpatch(jump_end, end);
        self.emit(OP_POP_TOP, 0);
    }

    unsafe fn compile_store(&mut self, node: *mut u8) {
        if node.is_null() { return; }
        let kind = unsafe { kind_of(node) };
        match kind {
            AstKind::Identifier => {
                let id = node as *const IdentifierNode;
                let name = (*id).name;
                self.add_name(name, (*id).len);
                if self.is_global(name, (*id).len) { self.emit(OP_STORE_GLOBAL, self.name_index(name)); }
                else if self.is_nonlocal(name, (*id).len) {
                    self.register_free(name, (*id).len);
                    self.emit(OP_STORE_DEREF, self.name_index(name));
                }
                else if let Some(idx) = self.find_varname(name, (*id).len) {
                    self.emit(OP_STORE_FAST, idx);
                } else if self.enclosing_has(name, (*id).len) {
                    /* Only reachable for a class body: a plain assignment in a
                     * function body is a local (find_varname above). CPython
                     * treats `class C: x = <outer local>` the same way. */
                    self.register_free(name, (*id).len);
                    self.emit(OP_STORE_DEREF, self.name_index(name));
                } else if self.in_function {
                    self.emit(OP_STORE_GLOBAL, self.name_index(name));
                } else {
                    self.emit(OP_STORE_NAME, self.name_index(name));
                }
            }
            AstKind::Attribute => {
                let a = node as *const AttributeNode;
                self.compile_expr((*a).value);
                /* Stack after the value + object: [value, obj]; STORE_ATTR pops
                 * value then obj, so the two must be swapped. ROT_THREE used to
                 * sit here and popped one item too many. */
                self.emit(OP_ROT_TWO, 0);
                self.add_name((*a).attr, (*a).attr_len);
                self.emit(OP_STORE_ATTR, self.name_index((*a).attr));
            }
            AstKind::Subscript => {
                let s = node as *const SubscriptNode;
                self.compile_expr((*s).value);
                self.compile_expr((*s).slice);
                /* [value, obj, key] → [obj, key, value]: STORE_SUBSCR pops
                 * value, key, obj in that order. Two ROT_THREE rotations
                 * ([x,y,z] → [z,x,y]) move the value to the top. */
                self.emit(OP_ROT_THREE, 0);
                self.emit(OP_ROT_THREE, 0);
                self.emit(OP_STORE_SUBSCR, 0);
            }
            /* `l[1:3] = ...` would have to replace a run of elements; the VM
             * has no opcode for it. Refusing the statement is honest — the old
             * code parsed `l[1:3] = x` as `l[1] = x` and wrote the wrong slot
             * while reporting success. */
            AstKind::Slice => {
                self.had_error = true;
                return;
            }
            AstKind::TupleNode | AstKind::ListNode => {
                /* Unpacking target: `a, b = ...` and `for k, v in ...`.
                 * compile_store had no branch here at all, so the tuple target
                 * was compiled as an expression and thrown away: `a, b = 1, 2`
                 * left both names unbound and `for k, v in pairs:` walked the
                 * loop with no k/v. UNPACK_SEQUENCE pushes the elements in
                 * reverse so the stores below pop them left to right. */
                let t = node as *const TupleNode;
                let n = (*t).n;
                let mut starred = false;
                for i in 0..n as usize {
                    let e = unsafe { *(*t).elts.add(i) };
                    if !e.is_null() && unsafe { kind_of(e) } == AstKind::Starred { starred = true; }
                }
                if starred {
                    /* `a, *rest = ...` needs a rest-list allocator the VM does
                     * not have yet; refuse instead of binding wrong names. */
                    self.had_error = true;
                    return;
                }
                self.emit(OP_UNPACK_SEQUENCE, n);
                for i in 0..n as usize {
                    let e = unsafe { *(*t).elts.add(i) };
                    self.compile_store(e);
                }
            }
            _ => {}
        }
    }

    unsafe fn compile_delete(&mut self, node: *mut u8) {
        if node.is_null() { return; }
        let kind = unsafe { kind_of(node) };
        match kind {
            AstKind::Identifier => {
                let id = node as *const IdentifierNode;
                let name = (*id).name;
                self.add_name(name, (*id).len);
                if self.is_global(name, (*id).len) { self.emit(OP_DELETE_GLOBAL, self.name_index(name)); }
                else if self.is_nonlocal(name, (*id).len) {
                    self.register_free(name, (*id).len);
                    self.emit(OP_DELETE_DEREF, self.name_index(name));
                }
                else if let Some(idx) = self.find_varname(name, (*id).len) {
                    self.emit(OP_DELETE_FAST, idx);
                } else if self.enclosing_has(name, (*id).len) {
                    self.register_free(name, (*id).len);
                    self.emit(OP_DELETE_DEREF, self.name_index(name));
                } else if self.in_function {
                    self.emit(OP_DELETE_GLOBAL, self.name_index(name));
                } else {
                    self.emit(OP_DELETE_NAME, self.name_index(name));
                }
            }
            AstKind::Attribute => {
                let a = node as *const AttributeNode;
                self.compile_expr((*a).value);
                self.add_name((*a).attr, (*a).attr_len);
                self.emit(OP_DELETE_ATTR, self.name_index((*a).attr));
            }
            AstKind::Subscript => {
                let s = node as *const SubscriptNode;
                self.compile_expr((*s).value);
                self.compile_expr((*s).slice);
                self.emit(OP_DELETE_SUBSCR, 0);
            }
            /* `del l[1:3]` has no opcode either; refuse rather than delete the
             * single element the old `[1:3]`-as-`[1]` parse pointed at. */
            AstKind::Slice => {
                self.had_error = true;
                return;
            }
            _ => {}
        }
    }

    /* ---- synthetic AST construction helpers (used during compile) ---- */

    unsafe fn mk_id_ptr(&mut self, name: *const u8, len: u16) -> *mut u8 {
        let p = self.arena_mut().alloc_t::<IdentifierNode>();
        if p.is_null() { return core::ptr::null_mut(); }
        unsafe {
            (*p).head.kind = AstKind::Identifier;
            (*p).name = name;
            (*p).len = len;
        }
        p as *mut u8
    }

    /* ---- flat code-object builder ---- */

    unsafe fn build_code_obj(&mut self) -> *mut u8 {
        let header_size = 20usize;  /* bc_len u32 + nconsts/nnames/nvarnames/nargs u16 ×4
                                 * + vararg/kwarg/ncellvars/nfreevars u16 ×4 */
        /* Names/varnames are written as (u16 length + bytes), so the budget has
         * to be the same sum the writer produces. This used to reserve
         * size_of::<pointer>() + 2 per entry — the layout from when they were
         * serialised as host pointers — which over-reserved 10 bytes for a 1
         * character name and *under*-reserved for anything longer than 8
         * bytes. The blob then overflowed its arena block by up to 2 bytes per
         * name, and the last bytes of the name landed on whatever was
         * allocated next: `def g(): raise ValueError('boom')` stored the name
         * as "ValueErr" + 05 00, so the function's LOAD_GLOBAL resolved
         * nothing and `raise` propagated a None. */
        let names_size = self.table_len(&self.name_lens[..self.n_names]);
        let varnames_size = self.table_len(&self.varname_lens[..self.n_varnames]);
        let cellnames_size = self.table_len(&self.cell_lens[..self.n_cells]);
        let freenames_size = self.table_len(&self.free_lens[..self.n_free]);
        let consts_size = self.consts_len();
        let total = header_size + self.bc_len + consts_size + names_size
                  + varnames_size + cellnames_size + freenames_size;
        let p = self.arena_mut().alloc(total, 8);
        if p.is_null() { return core::ptr::null_mut(); }
        unsafe {
            let mut cur = p as *mut u8;
            let bc_len = self.bc_len as u32;
            core::ptr::copy_nonoverlapping(&bc_len as *const u32 as *const u8, cur, 4);
            cur = cur.add(4);
            let nc = self.n_consts as u16;
            core::ptr::copy_nonoverlapping(&nc as *const u16 as *const u8, cur, 2);
            cur = cur.add(2);
            let nnames = self.n_names as u16;
            core::ptr::copy_nonoverlapping(&nnames as *const u16 as *const u8, cur, 2);
            cur = cur.add(2);
            let nv = self.n_varnames as u16;
            core::ptr::copy_nonoverlapping(&nv as *const u16 as *const u8, cur, 2);
            cur = cur.add(2);
            /* Header slot 5 used to be padding. It is now the positional
             * parameter count, so `py_call` can reject `f(1, 2)` for
             * `def f(a)` instead of quietly binding one local and returning a
             * value computed from a NULL. */
            let na = self.nargs;
            core::ptr::copy_nonoverlapping(&na as *const u16 as *const u8, cur, 2);
            cur = cur.add(2);
            /* `*args` / `**kwargs`: local slot indices, 0xFFFF when the
             * signature does not have one. Without these two the callee could
             * not tell "the caller passed one argument too many" from "pack the
             * rest", so every such call was a TypeError. */
            let va = self.vararg_idx;
            core::ptr::copy_nonoverlapping(&va as *const u16 as *const u8, cur, 2);
            cur = cur.add(2);
            let ka = self.kwarg_idx;
            core::ptr::copy_nonoverlapping(&ka as *const u16 as *const u8, cur, 2);
            cur = cur.add(2);
            /* Closure bookkeeping. Both counts are needed by the loader: the
             * runtime has to know how many cells to create when the frame
             * starts and how many names to take from the closure tuple. */
            let ncv = self.n_cells as u16;
            core::ptr::copy_nonoverlapping(&ncv as *const u16 as *const u8, cur, 2);
            cur = cur.add(2);
            let nfv = self.n_free as u16;
            core::ptr::copy_nonoverlapping(&nfv as *const u16 as *const u8, cur, 2);
            cur = cur.add(2);
            core::ptr::copy_nonoverlapping(self.bc.as_ptr(), cur, self.bc_len);
            cur = cur.add(self.bc_len);
            /* Constant table: one tag byte per entry, then its payload.
             *   0 = None, 1 = False, 2 = True, 3 = i64, 4 = f64,
             *   5 = str (u16 length + bytes),
             *   6 = nested code object (u32 blob length + the same layout) */
            for i in 0..self.n_consts {
                match self.consts[i] {
                    ConstVal::None => { *cur = 0; cur = cur.add(1); }
                    ConstVal::Bool(false) => { *cur = 1; cur = cur.add(1); }
                    ConstVal::Bool(true) => { *cur = 2; cur = cur.add(1); }
                    ConstVal::Int(v) => {
                        *cur = 3; cur = cur.add(1);
                        core::ptr::copy_nonoverlapping(&v as *const i64 as *const u8, cur, 8);
                        cur = cur.add(8);
                    }
                    ConstVal::Float(v) => {
                        *cur = 4; cur = cur.add(1);
                        core::ptr::copy_nonoverlapping(&v as *const f64 as *const u8, cur, 8);
                        cur = cur.add(8);
                    }
                    ConstVal::Str(data, len) => {
                        *cur = 5; cur = cur.add(1);
                        core::ptr::copy_nonoverlapping(&len as *const u16 as *const u8, cur, 2);
                        cur = cur.add(2);
                        if !data.is_null() && len > 0 {
                            core::ptr::copy_nonoverlapping(data, cur, len as usize);
                        }
                        cur = cur.add(len as usize);
                    }
                    ConstVal::Code(code, len) => {
                        *cur = 6; cur = cur.add(1);
                        core::ptr::copy_nonoverlapping(&len as *const u32 as *const u8, cur, 4);
                        cur = cur.add(4);
                        if !code.is_null() && len > 0 {
                            core::ptr::copy_nonoverlapping(code, cur, len as usize);
                        }
                        cur = cur.add(len as usize);
                    }
                }
            }
            for i in 0..self.n_names {
                /* Names are serialised as length + bytes, not as arena
                 * pointers: a blob that outlives the compiling process (or is
                 * handed to another process, as the host test does) cannot
                 * dereference the compiler's arena. */
                let len = self.name_lens[i];
                core::ptr::copy_nonoverlapping(&len as *const u16 as *const u8, cur, 2);
                cur = cur.add(2);
                if !self.names[i].is_null() && len > 0 {
                    core::ptr::copy_nonoverlapping(self.names[i], cur, len as usize);
                }
                cur = cur.add(len as usize);
            }
            for i in 0..self.n_varnames {
                let len = self.varname_lens[i];
                core::ptr::copy_nonoverlapping(&len as *const u16 as *const u8, cur, 2);
                cur = cur.add(2);
                if !self.varnames[i].is_null() && len > 0 {
                    core::ptr::copy_nonoverlapping(self.varnames[i], cur, len as usize);
                }
                cur = cur.add(len as usize);
            }
            for i in 0..self.n_cells {
                let len = self.cell_lens[i];
                core::ptr::copy_nonoverlapping(&len as *const u16 as *const u8, cur, 2);
                cur = cur.add(2);
                if !self.cell_names[i].is_null() && len > 0 {
                    core::ptr::copy_nonoverlapping(self.cell_names[i], cur, len as usize);
                }
                cur = cur.add(len as usize);
            }
            for i in 0..self.n_free {
                let len = self.free_lens[i];
                core::ptr::copy_nonoverlapping(&len as *const u16 as *const u8, cur, 2);
                cur = cur.add(2);
                if !self.free_names[i].is_null() && len > 0 {
                    core::ptr::copy_nonoverlapping(self.free_names[i], cur, len as usize);
                }
                cur = cur.add(len as usize);
            }
        }
        p
    }

    pub fn bytecode(&self) -> &[u8] { &self.bc[..self.bc_len] }
    pub fn bytecode_len(&self) -> usize { self.bc_len }
    pub fn names(&self) -> usize { self.n_names }
    pub fn varnames(&self) -> usize { self.n_varnames }
    pub fn consts(&self) -> usize { self.n_consts }

    /// Serialised size of the constant table (`build_code_obj` layout).
    pub fn consts_len(&self) -> usize {
        let mut n = 0usize;
        for i in 0..self.n_consts {
            n += match self.consts[i] {
                ConstVal::None | ConstVal::Bool(_) => 1,
                ConstVal::Int(_) | ConstVal::Float(_) => 9,
                ConstVal::Str(_, len) => 3 + len as usize,
                ConstVal::Code(_, len) => 5 + len as usize,
            };
        }
        n
    }

    /// Total size of the flat blob produced by `compile_module`. The caller
    /// needs it to hand the whole thing to the C VM.
    pub fn blob_len(&self) -> usize {
        20 + self.bc_len
            + self.consts_len()
            + self.table_len(&self.name_lens[..self.n_names])
            + self.table_len(&self.varname_lens[..self.n_varnames])
            + self.table_len(&self.cell_lens[..self.n_cells])
            + self.table_len(&self.free_lens[..self.n_free])
    }

    fn table_len(&self, lens: &[u16]) -> usize {
        let mut n = 0usize;
        for l in lens { n += 2 + *l as usize; }
        n
    }
}

/* ---- operator mappings ---- */

fn bin_bc_op(op: BinOpKind) -> u8 {
    match op {
        BinOpKind::Add => OP_BINARY_ADD,
        BinOpKind::Sub => OP_BINARY_SUB,
        BinOpKind::Mul => OP_BINARY_MUL,
        BinOpKind::Div => OP_BINARY_DIV,
        BinOpKind::Mod => OP_BINARY_MOD,
        BinOpKind::FloorDiv => OP_BINARY_FLOORDIV,
        BinOpKind::Pow => OP_BINARY_POWER,
        BinOpKind::And => OP_BINARY_AND,
        BinOpKind::Or => OP_BINARY_OR,
        BinOpKind::Xor => OP_BINARY_XOR,
        BinOpKind::LShift => OP_BINARY_LSHIFT,
        BinOpKind::RShift => OP_BINARY_RSHIFT,
    }
}
fn aug_bc_op(op: AugOpKind) -> u8 { bin_bc_op(match op {
    AugOpKind::Add => BinOpKind::Add,
    AugOpKind::Sub => BinOpKind::Sub,
    AugOpKind::Mul => BinOpKind::Mul,
    AugOpKind::Div => BinOpKind::Div,
    AugOpKind::Mod => BinOpKind::Mod,
    AugOpKind::FloorDiv => BinOpKind::FloorDiv,
    AugOpKind::Pow => BinOpKind::Pow,
    AugOpKind::And => BinOpKind::And,
    AugOpKind::Or => BinOpKind::Or,
    AugOpKind::Xor => BinOpKind::Xor,
    AugOpKind::LShift => BinOpKind::LShift,
    AugOpKind::RShift => BinOpKind::RShift,
}) }
fn unary_bc_op(op: UnaryOpKind) -> u8 {
    match op {
        UnaryOpKind::Neg => OP_UNARY_NEG,
        UnaryOpKind::Pos => OP_UNARY_POS,
        UnaryOpKind::Invert => OP_UNARY_INVERT,
        UnaryOpKind::Not => OP_UNARY_NOT,
    }
}
/* A chain node stores its operators as the raw `CmpOpKind as u8` bytes, so the
 * compiler needs the way back. An out-of-range byte can only come from a
 * corrupted blob; answering `Eq` keeps the run alive instead of reading an
 * invalid enum value. */
fn op_from_u8(op: u8) -> CmpOpKind {
    match op {
        1 => CmpOpKind::Ne,
        2 => CmpOpKind::Lt,
        3 => CmpOpKind::Le,
        4 => CmpOpKind::Gt,
        5 => CmpOpKind::Ge,
        6 => CmpOpKind::Is,
        7 => CmpOpKind::IsNot,
        8 => CmpOpKind::In,
        9 => CmpOpKind::NotIn,
        _ => CmpOpKind::Eq,
    }
}
fn cmp_bc_op(op: CmpOpKind) -> u8 {
    match op {
        CmpOpKind::Eq => OP_COMPARE_EQ,
        CmpOpKind::Ne => OP_COMPARE_NE,
        CmpOpKind::Lt => OP_COMPARE_LT,
        CmpOpKind::Le => OP_COMPARE_LE,
        CmpOpKind::Gt => OP_COMPARE_GT,
        CmpOpKind::Ge => OP_COMPARE_GE,
        CmpOpKind::Is => OP_COMPARE_IS,
        CmpOpKind::IsNot => OP_COMPARE_ISNOT,
        CmpOpKind::In => OP_COMPARE_IN,
        CmpOpKind::NotIn => OP_COMPARE_NOTIN,
    }
}
