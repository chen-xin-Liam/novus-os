//! nus-python - AST node definitions.
//!
//! All nodes live in the bump arena (`arena.rs`) so we store raw pointers
//! instead of `Box`. A node is identified by its `kind` byte at offset 0;
//! compiler/parser convert the common `*mut Node` to a typed pointer via
//! `node::<T>(p)` based on `kind`.

#![allow(dead_code)]

use crate::py::arena::Arena;

/// Maximum nested depth the compiler walks before giving up. Matches the C VM
/// frame depth so a deep function definition can't blow the call stack.
pub const MAX_DEPTH: u16 = 32;

/// Union of AST node kinds. Order is insignificant — compiler only cares
/// about the discriminant.
#[repr(u8)]
#[derive(Clone, Copy, PartialEq, Eq)]
pub enum AstKind {
    /* Literals */
    Int = 0,
    Float,
    Str,
    Bool,
    NoneVal,

    /* Names */
    Identifier,

    /* Expressions */
    BinOp,
    UnaryOp,
    Compare,
    BoolOp,
    Call,
    Attribute,
    Subscript,

    /* Collections */
    TupleNode,
    ListNode,
    DictNode,
    SetNode,

    /* Simple statements */
    Assign,
    AugAssign,
    Return,
    Yield,
    Raise,
    ExprStmt,  /* bare expression as a statement */
    Delete,
    Pass,
    Break,
    Continue,
    Global,
    Nonlocal,

    /* Compound statements */
    FunctionDef,
    ClassDef,
    Import,
    ImportFrom,
    For,
    While,
    If,
    Try,
    With,
    /* `assert test [, msg]` — kept last so the earlier discriminants (which
     * are baked into node heads built by the parser) keep their values. */
    Assert,
    /* `*expr` inside a list / tuple / set literal and `**expr` inside a dict
     * literal. Appended after Assert so every earlier discriminant keeps the
     * value the parser already bakes into node heads. */
    Starred,
    /* `[elt for ...]` / `{elt for ...}` / `{k: v for ...}`. Appended after
     * Starred for the same reason. */
    Comp,
    /* `a < b < c`: a chain of comparisons. It cannot be a binary Compare node:
     * the parser used to fold the chain left, so `1 < 3 < 2` was
     * `(1 < 3) < 2` — and `True < 2` is true, so the answer was the opposite
     * of Python's. Appended after Comp so every earlier discriminant keeps
     * the value the parser bakes into node heads. */
    CompareChain,
    /* `x[a:b]` / `x[a:b:c]`. Every part is optional; before this there was no
     * slice node at all, and parse_subscript() stopped at the ':' — so
     * `s[:5]` silently delivered `s[None]`… and `l[1:3]` delivered `l[1]`. */
    Slice,
    /* `lambda a, b=1: a + b`. There was no lambda at all: the parser had no
     * branch for the keyword, so the whole statement the lambda appeared in
     * was thrown away by resync() — `f = lambda x: x` left `f` undefined
     * (NameError) and `sorted(..., key=lambda t: t[1])` silently dropped the
     * key. Appended after Slice so every earlier discriminant keeps the value
     * the parser bakes into node heads. */
    Lambda,
}

/* -------------------------------------------------------------------------
 * Common head — every node begins with this so we can peek `kind` from a
 * raw `*mut u8` before knowing the struct layout.
 * ------------------------------------------------------------------------- */

#[repr(C)]
pub struct NodeHead {
    pub kind: AstKind,
    pub lineno: u16,
    pub _pad: u16,
}

#[inline]
pub unsafe fn kind_of(p: *const u8) -> AstKind {
    (*(p as *const NodeHead)).kind
}

/// Cast a generic `*mut u8` (arena ptr) to a typed node pointer.
/// Caller must guarantee `kind_of(p) == <T as Node>::KIND`.
#[inline]
pub unsafe fn node<T: Node>(p: *mut u8) -> *mut T {
    p as *mut T
}

pub trait Node {
    const KIND: AstKind;
}

/* -------------------------------------------------------------------------
 * Literals
 * ------------------------------------------------------------------------- */

#[repr(C)]
pub struct IntNode {
    pub head: NodeHead,
    pub value: i64,
}

#[repr(C)]
pub struct FloatNode {
    pub head: NodeHead,
    pub value: f64,
}

#[repr(C)]
pub struct StrNode {
    pub head: NodeHead,
    pub data: *const u8,  /* arena-allocated UTF-8 bytes */
    pub len: u16,
    pub _pad: u16,
}

#[repr(C)]
pub struct BoolNode {
    pub head: NodeHead,
    pub value: u8,
    pub _pad: [u8; 7],
}

/* -------------------------------------------------------------------------
 * Names
 * ------------------------------------------------------------------------- */

#[repr(C)]
pub struct IdentifierNode {
    pub head: NodeHead,
    pub name: *const u8,  /* arena bytes */
    pub len: u16,
    pub _pad: u16,
}

/* -------------------------------------------------------------------------
 * Binary/unary/boolean/compare ops
 * ------------------------------------------------------------------------- */

#[repr(u8)]
#[derive(Clone, Copy)]
pub enum BinOpKind {
    Add, Sub, Mul, Div, Mod, FloorDiv, Pow,
    And, Or, Xor, LShift, RShift,
}

#[repr(u8)]
#[derive(Clone, Copy)]
pub enum UnaryOpKind {
    Neg, Pos, Invert, Not,
}

#[repr(u8)]
#[derive(Clone, Copy)]
pub enum CmpOpKind {
    Eq, Ne, Lt, Le, Gt, Ge, Is, IsNot, In, NotIn,
}

#[repr(u8)]
#[derive(Clone, Copy, PartialEq, Eq)]
pub enum BoolOpKind {
    And, Or,
}

#[repr(C)]
pub struct BinOpNode {
    pub head: NodeHead,
    pub op: BinOpKind,
    pub _pad: u16,
    pub left: *mut u8,
    pub right: *mut u8,
}

#[repr(C)]
pub struct UnaryOpNode {
    pub head: NodeHead,
    pub op: UnaryOpKind,
    pub _pad: u16,
    pub operand: *mut u8,
}

/* Same layout as UnaryOpNode so the cast helpers keep working; `op` is unused. */
#[repr(C)]
pub struct StarredNode {
    pub head: NodeHead,
    pub op: UnaryOpKind,
    pub _pad: u16,
    pub operand: *mut u8,
}

#[repr(C)]
pub struct CompareNode {
    pub head: NodeHead,
    pub op: CmpOpKind,
    pub _pad: u16,
    pub left: *mut u8,
    pub right: *mut u8,
}

/// `a < b < c ...` — `n` comparisons over `n + 1` operands.
///
/// Every operand is evaluated exactly once, in source order, and the chain
/// stops at the first false comparison, which is Python's contract for
/// `a < b < c` (it is *not* `(a < b) < c`). `ops[i]` is a `CmpOpKind` byte,
/// `operands[i]` is the i-th operand (`operands[0]` is the leftmost).
#[repr(C)]
pub struct CompareChainNode {
    pub head: NodeHead,
    pub n: u16,
    pub _pad: u16,
    pub ops: *mut u8,
    pub operands: *mut *mut u8,
}

/// `x[lower:upper:step]`. `mask` bit 0/1/2 says which parts were spelled
/// (a part that was omitted keeps a null pointer). `value` is the object
/// being sliced: a slice is its own node rather than a Subscript with a
/// special key, because the parser returns it from parse_subscript() and no
/// enclosing node would push the object on the stack.
#[repr(C)]
pub struct SliceNode {
    pub head: NodeHead,
    pub mask: u16,
    pub _pad: u16,
    pub value: *mut u8,
    pub lower: *mut u8,
    pub upper: *mut u8,
    pub step: *mut u8,
}

pub const SLICE_LOWER: u16 = 1;
pub const SLICE_UPPER: u16 = 2;
pub const SLICE_STEP: u16 = 4;

#[repr(C)]
pub struct BoolOpNode {
    pub head: NodeHead,
    pub op: BoolOpKind,
    pub _pad: u16,
    pub values: *mut *mut u8,  /* arena ptr array (left-assoc chain) */
    pub n: u16,
    pub _pad2: u16,
}

/* -------------------------------------------------------------------------
 * Call / Attribute / Subscript
 * ------------------------------------------------------------------------- */

/// Upper bound on arguments per call (positional block and keyword block each).
/// It is also the stride between the positional and the keyword kind bytes in
/// `CallNode::kinds`, so the compiler finds `kinds[CALL_ARG_MAX + k]` without
/// having to know how many positional arguments there turned out to be.
pub const CALL_ARG_MAX: u16 = 16;

#[repr(C)]
pub struct CallNode {
    pub head: NodeHead,
    pub func: *mut u8,
    pub args: *mut *mut u8,
    pub nargs: u16,
    /* Keyword arguments, in source order: `args[nargs..]` would be the natural
     * home, but a later `*expr` grows nargs and would then overwrite an
     * already-stored keyword, so they live in their own array. `kwnames[k]` /
     * `kwlens[k]` hold the spelled name (null for `**expr`). Keeping them out
     * of `nargs` is what lets the call still be a normal positional call when
     * nkw == 0. */
    pub nkw: u16,
    pub kwvals: *mut *mut u8,
    pub kwnames: *mut *const u8,
    pub kwlens: *mut u16,
    /* Argument kinds: kinds[0..nargs] for the positional block, kinds[nargs+k]
     * for keyword k. 0 = plain positional, 1 = `*expr`, 2 = `name=expr`,
     * 3 = `**expr`. Before this the `*` of `print(*[1, 2])` was left on the
     * token stream, parse_expr() turned it into a bogus value and the call
     * printed "None 2"; `f(**d)` did not even parse. */
    pub kinds: *mut u8,
}

#[repr(C)]
pub struct AttributeNode {
    pub head: NodeHead,
    pub value: *mut u8,
    pub attr: *const u8,
    pub attr_len: u16,
    pub _pad: u16,
}

#[repr(C)]
pub struct SubscriptNode {
    pub head: NodeHead,
    pub value: *mut u8,
    pub slice: *mut u8,
}

/* -------------------------------------------------------------------------
 * Collections — all children stored in an arena-owned pointer array
 * ------------------------------------------------------------------------- */

#[repr(C)]
pub struct TupleNode {
    pub head: NodeHead,
    pub elts: *mut *mut u8,
    pub n: u16,
    pub _pad: u16,
}

#[repr(C)]
pub struct ListNode {
    pub head: NodeHead,
    pub elts: *mut *mut u8,
    pub n: u16,
    pub _pad: u16,
}

#[repr(C)]
pub struct DictNode {
    pub head: NodeHead,
    pub keys: *mut *mut u8,
    pub values: *mut *mut u8,
    pub n: u16,
    pub _pad: u16,
}

#[repr(C)]
pub struct SetNode {
    pub head: NodeHead,
    pub elts: *mut *mut u8,
    pub n: u16,
    pub _pad: u16,
}

/* -------------------------------------------------------------------------
 * Statements
 * ------------------------------------------------------------------------- */

#[repr(u8)]
#[derive(Clone, Copy)]
pub enum AugOpKind {
    Add, Sub, Mul, Div, Mod, FloorDiv, Pow,
    And, Or, Xor, LShift, RShift,
}

#[repr(C)]
pub struct AssignNode {
    pub head: NodeHead,
    pub targets: *mut *mut u8,  /* multiple targets for a, b = ... */
    pub ntargets: u16,
    pub _pad: u16,
    pub value: *mut u8,
}

#[repr(C)]
pub struct AugAssignNode {
    pub head: NodeHead,
    pub op: AugOpKind,
    pub _pad: u16,
    pub target: *mut u8,
    pub value: *mut u8,
}

#[repr(C)]
pub struct ReturnNode {
    pub head: NodeHead,
    pub value: *mut u8,  /* null = bare return */
}

#[repr(C)]
pub struct RaiseNode {
    pub head: NodeHead,
    pub exc: *mut u8,  /* null = bare raise */
    pub cause: *mut u8, /* null when not "from E" */
}

#[repr(C)]
pub struct AssertNode {
    pub head: NodeHead,
    pub test: *mut u8,
    pub msg: *mut u8,  /* null when the assert carries no message */
}

#[repr(C)]
pub struct ExprStmtNode {
    pub head: NodeHead,
    pub expr: *mut u8,
}

#[repr(C)]
pub struct DeleteNode {
    pub head: NodeHead,
    pub targets: *mut *mut u8,
    pub n: u16,
    pub _pad: u16,
}

#[repr(C)]
pub struct GlobalNode {
    pub head: NodeHead,
    pub names: *const *const u8,  /* arena ptrs to IdentifierNode.name */
    pub lens: *const u16,
    pub n: u16,
    pub _pad: u16,
}

#[repr(C)]
pub struct NonlocalNode {
    pub head: NodeHead,
    pub names: *const *const u8,
    pub lens: *const u16,
    pub n: u16,
    pub _pad: u16,
}

/* -------------------------------------------------------------------------
 * Compound statements
 * ------------------------------------------------------------------------- */

#[repr(C)]
pub struct FunctionDefNode {
    pub head: NodeHead,
    pub name: *const u8,
    pub name_len: u16,
    pub _pad: u16,
    pub args_names: *const *const u8,  /* arena: each entry is a name ptr */
    pub args_lens: *const u16,
    pub nargs: u16,
    pub _pad2: u16,
    pub body: *mut *mut u8,
    pub nbody: u16,
    pub is_async: u8,
    pub has_vararg: u8,   /* signature had `*name` */
    pub has_kwarg: u8,    /* signature had `**name` */
    pub _pad3: u8,
    pub vararg_name: *const u8,
    pub vararg_len: u16,
    pub _pad4: u16,
    pub kwarg_name: *const u8,
    pub kwarg_len: u16,
    pub _pad5: u16,
    /* Default values for trailing parameters: `def f(a, b=1, c=2)` stores two
     * expressions here and evaluates them in the *defining* frame, which is
     * what Python does (the default is bound once, at `def` time). Entry i
     * belongs to parameter nargs - ndefaults + i. */
    pub defaults: *mut *mut u8,
    pub ndefaults: u16,
    /* 1 = the signature is not a legal one (`def f(a=1, b)`). The parser cannot
     * report it to the user by itself, so the compiler refuses to produce a
     * code object for the module instead of binding `b` to `a`'s default. */
    pub sig_error: u8,
    pub _pad6: u8,
}

/* `lambda a, b=1: a + b`: parameters exactly like a `def` signature, and a
 * single expression (not a suite) as the body. */
#[repr(C)]
pub struct LambdaNode {
    pub head: NodeHead,
    pub args_names: *const *const u8,
    pub args_lens: *const u16,
    pub nargs: u16,
    pub _pad: u16,
    pub body: *mut u8,
    pub defaults: *mut *mut u8,
    pub ndefaults: u16,
    pub sig_error: u8,
    pub _pad2: u8,
}

#[repr(C)]
pub struct ClassDefNode {
    pub head: NodeHead,
    pub name: *const u8,
    pub name_len: u16,
    pub _pad: u16,
    pub bases: *mut *mut u8,
    pub nbases: u16,
    pub _pad2: u16,
    pub body: *mut *mut u8,
    pub nbody: u16,
}

#[repr(C)]
pub struct ImportNode {
    pub head: NodeHead,
    pub names: *const *const u8,    /* module name ptrs */
    pub name_lens: *const u16,
    pub as_names: *const *const u8, /* or null if no as */
    pub as_lens: *const u16,
    pub n: u16,
    pub _pad: u16,
}

#[repr(C)]
pub struct ImportFromNode {
    pub head: NodeHead,
    pub module: *const u8,
    pub module_len: u16,
    pub level: u8,       /* leading dots (relative import) */
    pub _pad1: u8,
    pub names: *const *const u8,
    pub name_lens: *const u16,
    pub n: u16,
    pub _pad2: u16,
}

#[repr(C)]
pub struct ForNode {
    pub head: NodeHead,
    pub target: *mut u8,
    pub iter: *mut u8,
    pub body: *mut *mut u8,
    pub nbody: u16,
    pub _pad: u16,
    pub orelse: *mut *mut u8,
    pub nor: u16,
    pub _pad2: u16,
}

#[repr(C)]
pub struct WhileNode {
    pub head: NodeHead,
    pub cond: *mut u8,
    pub body: *mut *mut u8,
    pub nbody: u16,
    pub _pad: u16,
    pub orelse: *mut *mut u8,
    pub nor: u16,
    pub _pad2: u16,
}

#[repr(C)]
pub struct IfNode {
    pub head: NodeHead,
    pub cond: *mut u8,
    pub body: *mut *mut u8,
    pub nbody: u16,
    pub _pad: u16,
    pub orelse: *mut *mut u8,
    pub nor: u16,
    pub _pad2: u16,
}

/* one except clause */
#[repr(C)]
pub struct ExceptClause {
    pub exc_type: *mut u8,
    pub as_name: *const u8,  /* null if no "as" */
    pub as_len: u16,
    pub _pad: u16,
    pub body: *mut *mut u8,
    pub nbody: u16,
    pub _pad2: u16,
}

#[repr(C)]
pub struct TryNode {
    pub head: NodeHead,
    pub body: *mut *mut u8,
    pub nbody: u16,
    pub _pad: u16,
    pub excepts: *mut ExceptClause,  /* arena array */
    pub nexcepts: u16,
    pub _pad2: u16,
    pub orelse: *mut *mut u8,
    pub nor: u16,
    pub _pad3: u16,
    pub finally: *mut *mut u8,
    pub nfin: u16,
    pub _pad4: u16,
}

#[repr(C)]
pub struct WithItem {
    pub expr: *mut u8,
    pub var: *mut u8,  /* null if no "as" */
}

#[repr(C)]
pub struct WithNode {
    pub head: NodeHead,
    pub items: *mut WithItem,
    pub nitems: u16,
    pub _pad: u16,
    pub body: *mut *mut u8,
    pub nbody: u16,
    pub _pad2: u16,
}

/* -------------------------------------------------------------------------
 * Yield / Pass / Break / Continue are leaf nodes with just a head.
 * ------------------------------------------------------------------------- */

#[repr(C)]
pub struct YieldNode {
    pub head: NodeHead,
    pub value: *mut u8,  /* null = bare yield */
}

/* -------------------------------------------------------------------------
 * Comprehensions — `[e for t in it if c ...]`, `{e for ...}`, `{k: v for ...}`
 * ------------------------------------------------------------------------- */

/// Clause count and per-clause `if` count bounds. Both are small on purpose:
/// each nested clause is another open iterator on the operand stack.
pub const COMP_MAX_CLAUSES: u16 = 8;
pub const COMP_MAX_IFS: u16 = 8;

#[repr(C)]
pub struct CompNode {
    pub head: NodeHead,
    /// 0 = list, 1 = set, 2 = dict (`key` holds the key expression then).
    pub form: u8,
    pub _pad: u8,
    pub nclauses: u16,
    /// One entry per clause, in source order.
    pub targets: *mut *mut u8,
    pub iters: *mut *mut u8,
    /// `ifs[i]` holds `nifs[i]` condition expressions for clause i.
    pub ifs: *mut *mut *mut u8,
    pub nifs: *mut u16,
    /// List/set element, or the dict value.
    pub elt: *mut u8,
    /// Dict key (null for list/set comprehensions).
    pub key: *mut u8,
}

/* -------------------------------------------------------------------------
 * Allocator helpers — call `arena.alloc_t::<T>()` to create a node with
 * its `kind` byte already set from the const generic below.
 * ------------------------------------------------------------------------- */

macro_rules! impl_node_kind {
    ($t:ty, $k:expr) => {
        impl Node for $t {
            const KIND: AstKind = $k;
        }
    };
}

impl_node_kind!(IntNode, AstKind::Int);
impl_node_kind!(FloatNode, AstKind::Float);
impl_node_kind!(StrNode, AstKind::Str);
impl_node_kind!(BoolNode, AstKind::Bool);
impl_node_kind!(IdentifierNode, AstKind::Identifier);
impl_node_kind!(BinOpNode, AstKind::BinOp);
impl_node_kind!(UnaryOpNode, AstKind::UnaryOp);
impl_node_kind!(CompareNode, AstKind::Compare);
impl_node_kind!(CompareChainNode, AstKind::CompareChain);
impl_node_kind!(SliceNode, AstKind::Slice);
impl_node_kind!(BoolOpNode, AstKind::BoolOp);
impl_node_kind!(CallNode, AstKind::Call);
impl_node_kind!(AttributeNode, AstKind::Attribute);
impl_node_kind!(SubscriptNode, AstKind::Subscript);
impl_node_kind!(TupleNode, AstKind::TupleNode);
impl_node_kind!(ListNode, AstKind::ListNode);
impl_node_kind!(DictNode, AstKind::DictNode);
impl_node_kind!(SetNode, AstKind::SetNode);
impl_node_kind!(AssignNode, AstKind::Assign);
impl_node_kind!(AugAssignNode, AstKind::AugAssign);
impl_node_kind!(ReturnNode, AstKind::Return);
impl_node_kind!(RaiseNode, AstKind::Raise);
impl_node_kind!(ExprStmtNode, AstKind::ExprStmt);
impl_node_kind!(DeleteNode, AstKind::Delete);
impl_node_kind!(FunctionDefNode, AstKind::FunctionDef);
impl_node_kind!(LambdaNode, AstKind::Lambda);
impl_node_kind!(ClassDefNode, AstKind::ClassDef);
impl_node_kind!(ImportNode, AstKind::Import);
impl_node_kind!(ImportFromNode, AstKind::ImportFrom);
impl_node_kind!(ForNode, AstKind::For);
impl_node_kind!(WhileNode, AstKind::While);
impl_node_kind!(IfNode, AstKind::If);
impl_node_kind!(TryNode, AstKind::Try);
impl_node_kind!(WithNode, AstKind::With);
impl_node_kind!(YieldNode, AstKind::Yield);
impl_node_kind!(GlobalNode, AstKind::Global);
impl_node_kind!(NonlocalNode, AstKind::Nonlocal);
impl_node_kind!(AssertNode, AstKind::Assert);
impl_node_kind!(StarredNode, AstKind::Starred);
impl_node_kind!(CompNode, AstKind::Comp);

/// Allocate a fresh node of type T from the arena with kind + lineno set.
/// Returns null on OOM.
pub fn make<T: Node>(arena: &mut Arena, lineno: u16) -> *mut T {
    let p = arena.alloc_t::<T>();
    if p.is_null() {
        return core::ptr::null_mut();
    }
    unsafe {
        let head = p as *mut NodeHead;
        (*head).kind = T::KIND;
        (*head).lineno = lineno;
        (*head)._pad = 0;
    }
    p
}
