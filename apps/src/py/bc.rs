//! nus-python - bytecode opcode constants (Rust-side copy of py.h).
//!
//! These must stay in lockstep with the C-side `PyOpcode` enum in py.h
//! so the Rust compiler emits opcodes the C VM understands.

pub const OP_LOAD_CONST: u8 = 0x00;
pub const OP_LOAD_NAME: u8 = 0x01;
pub const OP_STORE_NAME: u8 = 0x02;
pub const OP_DELETE_NAME: u8 = 0x03;

pub const OP_LOAD_FAST: u8 = 0x04;
pub const OP_STORE_FAST: u8 = 0x05;
pub const OP_DELETE_FAST: u8 = 0x06;

pub const OP_LOAD_GLOBAL: u8 = 0x07;
pub const OP_STORE_GLOBAL: u8 = 0x08;
pub const OP_DELETE_GLOBAL: u8 = 0x09;

pub const OP_LOAD_DEREF: u8 = 0x0A;
pub const OP_STORE_DEREF: u8 = 0x0B;

pub const OP_LOAD_ATTR: u8 = 0x0C;
pub const OP_STORE_ATTR: u8 = 0x0D;
pub const OP_DELETE_ATTR: u8 = 0x0E;

pub const OP_LOAD_SUBSCR: u8 = 0x0F;
pub const OP_STORE_SUBSCR: u8 = 0x10;
pub const OP_DELETE_SUBSCR: u8 = 0x11;

pub const OP_BINARY_ADD: u8 = 0x12;
pub const OP_BINARY_SUB: u8 = 0x13;
pub const OP_BINARY_MUL: u8 = 0x14;
pub const OP_BINARY_DIV: u8 = 0x15;
pub const OP_BINARY_MOD: u8 = 0x16;
pub const OP_BINARY_FLOORDIV: u8 = 0x17;
pub const OP_BINARY_POWER: u8 = 0x18;
pub const OP_BINARY_AND: u8 = 0x19;
pub const OP_BINARY_OR: u8 = 0x1A;
pub const OP_BINARY_XOR: u8 = 0x1B;
pub const OP_BINARY_LSHIFT: u8 = 0x1C;
pub const OP_BINARY_RSHIFT: u8 = 0x1D;

pub const OP_UNARY_NEG: u8 = 0x1E;
pub const OP_UNARY_POS: u8 = 0x1F;
pub const OP_UNARY_INVERT: u8 = 0x20;
pub const OP_UNARY_NOT: u8 = 0x21;

pub const OP_COMPARE_EQ: u8 = 0x22;
pub const OP_COMPARE_NE: u8 = 0x23;
pub const OP_COMPARE_LT: u8 = 0x24;
pub const OP_COMPARE_LE: u8 = 0x25;
pub const OP_COMPARE_GT: u8 = 0x26;
pub const OP_COMPARE_GE: u8 = 0x27;
pub const OP_COMPARE_IS: u8 = 0x28;
pub const OP_COMPARE_ISNOT: u8 = 0x29;
pub const OP_COMPARE_IN: u8 = 0x2A;
pub const OP_COMPARE_NOTIN: u8 = 0x2B;

pub const OP_JUMP_ABSOLUTE: u8 = 0x2C;
pub const OP_POP_JUMP_IF_FALSE: u8 = 0x2D;
pub const OP_POP_JUMP_IF_TRUE: u8 = 0x2E;

pub const OP_CALL_FUNCTION: u8 = 0x2F;
pub const OP_RETURN_VALUE: u8 = 0x30;

pub const OP_BUILD_LIST: u8 = 0x31;
pub const OP_BUILD_TUPLE: u8 = 0x32;
pub const OP_BUILD_DICT: u8 = 0x33;
pub const OP_BUILD_SET: u8 = 0x34;
pub const OP_MAKE_FUNCTION: u8 = 0x35;
pub const OP_LOAD_BUILD_CLASS: u8 = 0x36;
pub const OP_BUILD_CLASS: u8 = 0x37;

pub const OP_POP_TOP: u8 = 0x38;
pub const OP_DUP_TOP: u8 = 0x39;
pub const OP_ROT_TWO: u8 = 0x3A;
pub const OP_ROT_THREE: u8 = 0x3B;

pub const OP_IMPORT_NAME: u8 = 0x3C;
pub const OP_RAISE_VARARGS: u8 = 0x3D;

// Extended opcodes not yet in py.h (will be added as we expand)
pub const OP_SETUP_FINALLY: u8 = 0x3E;
pub const OP_SETUP_EXCEPT: u8 = 0x4B;
pub const OP_RERAISE: u8 = 0x4C;
/// `break` / `continue` that has to leave a `try:` first. Arg = the offset to
/// land on *after* the finally bodies in between have run; the VM parks it in
/// the frame and replays it from the finally body's trailing RERAISE.
pub const OP_JUMP_UNWIND: u8 = 0x4D;
pub const OP_POP_FINALLY: u8 = 0x3F;
pub const OP_POP_JUMP_IF_NONE: u8 = 0x40;
pub const OP_POP_JUMP_IF_NOT_NONE: u8 = 0x41;
pub const OP_JUMP_IF_FALSE_OR_POP: u8 = 0x42;
pub const OP_JUMP_IF_TRUE_OR_POP: u8 = 0x43;
pub const OP_JUMP_IF_NOT_NONE_OR_POP: u8 = 0x44;
pub const OP_JUMP_IF_NONE_OR_POP: u8 = 0x45;
pub const OP_PRECALL: u8 = 0x46;
pub const OP_CALL_METHOD: u8 = 0x47;
pub const OP_KW_NAMES: u8 = 0x48;
pub const OP_LOAD_NEXT: u8 = 0x49;
/// `except <cls>` type test. Stack: [exc, cls] -> [exc, bool].
pub const OP_EXCEPT_MATCH: u8 = 0x4A;

/// Call with keyword arguments. Operand packs `npos | (nkw << 8)`.
/// Stack layout (bottom → top): func, the positional values, then the keyword
/// values, then one name string per keyword. The names ride as string constants
/// (`LOAD_CONST`), so no extra opcode is needed to push them.
pub const OP_CALL_FUNCTION_KW: u8 = 0x4E;

/// `*expr` unpacking into the argument list being built: `[list, iterable] -> [list]`.
pub const OP_LIST_EXTEND: u8 = 0x4F;
/// `**expr` merging into the keyword dict being built: `[dict, mapping] -> [dict]`.
pub const OP_DICT_MERGE: u8 = 0x50;
/// Call with runtime-built arguments: `[func, args-list, kwargs-dict|None] -> [result]`.
pub const OP_CALL_FUNCTION_EX: u8 = 0x51;
/// `*expr` inside a set literal: `[set, iterable] -> [set]`.
pub const OP_SET_EXTEND: u8 = 0x52;
/// `(*a, 1)` — the list built for the star is turned into a tuple: `[list] -> [tuple]`.
pub const OP_LIST_TO_TUPLE: u8 = 0x53;
/// `{**a, 'b': 1}` — merge a mapping into a dict literal (later key wins):
/// `[dict, mapping] -> [dict]`.
pub const OP_DICT_UPDATE: u8 = 0x54;
/// `del x` on a captured variable: the cell behind `x` is emptied. The operand
/// of every DEREF opcode is a *name* index, so the frame can resolve a cell
/// that was only discovered after the surrounding code had been emitted.
pub const OP_DELETE_DEREF: u8 = 0x55;
/// Unpacking store target (`a, b = ...` / `for k, v in ...`).
pub const OP_UNPACK_SEQUENCE: u8 = 0x56;

/// `[... for ...]`: append the value on top of the stack to the accumulator
/// comprehension list. Operand = number of live cursors between the two, i.e.
/// the clause count: after the value is popped the list is `arg` slots down.
pub const OP_LIST_COMP_APPEND: u8 = 0x57;
/// `{... for ...}`: same, into the accumulator set.
pub const OP_SET_COMP_ADD: u8 = 0x58;
/// `{k: v for ...}`: stack `[..., acc, cursors..., key, val]` -> `acc[key] = val`.
pub const OP_DICT_COMP_SET: u8 = 0x59;
/// `x[a:b:c]`: the object and the parts that were spelled are already on the
/// stack (lower, upper, step — in that order, only the ones named by the
/// operand's bits). Result replaces all of them. Before this opcode there was
/// no slice form at all: `l[1:3]` compiled to `l[1]`, because the parser
/// stopped at the ':' and re-synced past it.
pub const OP_LOAD_SLICE: u8 = 0x5A;

/// Short opcode name for debug printing (used by disassembler).
pub fn op_name(op: u8) -> &'static str {
    match op {
        0x00 => "LOAD_CONST",
        0x01 => "LOAD_NAME",
        0x02 => "STORE_NAME",
        0x03 => "DELETE_NAME",
        0x04 => "LOAD_FAST",
        0x05 => "STORE_FAST",
        0x06 => "DELETE_FAST",
        0x07 => "LOAD_GLOBAL",
        0x08 => "STORE_GLOBAL",
        0x09 => "DELETE_GLOBAL",
        0x0A => "LOAD_DEREF",
        0x0B => "STORE_DEREF",
        0x0C => "LOAD_ATTR",
        0x0D => "STORE_ATTR",
        0x0E => "DELETE_ATTR",
        0x0F => "LOAD_SUBSCR",
        0x10 => "STORE_SUBSCR",
        0x11 => "DELETE_SUBSCR",
        0x12 => "BINARY_ADD",
        0x13 => "BINARY_SUB",
        0x14 => "BINARY_MUL",
        0x15 => "BINARY_DIV",
        0x16 => "BINARY_MOD",
        0x17 => "BINARY_FLOORDIV",
        0x18 => "BINARY_POWER",
        0x19 => "BINARY_AND",
        0x1A => "BINARY_OR",
        0x1B => "BINARY_XOR",
        0x1C => "BINARY_LSHIFT",
        0x1D => "BINARY_RSHIFT",
        0x1E => "UNARY_NEG",
        0x1F => "UNARY_POS",
        0x20 => "UNARY_INVERT",
        0x21 => "UNARY_NOT",
        0x22 => "COMPARE_EQ",
        0x23 => "COMPARE_NE",
        0x24 => "COMPARE_LT",
        0x25 => "COMPARE_LE",
        0x26 => "COMPARE_GT",
        0x27 => "COMPARE_GE",
        0x28 => "COMPARE_IS",
        0x29 => "COMPARE_ISNOT",
        0x2A => "COMPARE_IN",
        0x2B => "COMPARE_NOTIN",
        0x2C => "JUMP_ABSOLUTE",
        0x2D => "POP_JUMP_IF_FALSE",
        0x2E => "POP_JUMP_IF_TRUE",
        0x2F => "CALL_FUNCTION",
        0x30 => "RETURN_VALUE",
        0x31 => "BUILD_LIST",
        0x32 => "BUILD_TUPLE",
        0x33 => "BUILD_DICT",
        0x34 => "BUILD_SET",
        0x35 => "MAKE_FUNCTION",
        0x36 => "LOAD_BUILD_CLASS",
        0x37 => "BUILD_CLASS",
        0x38 => "POP_TOP",
        0x39 => "DUP_TOP",
        0x3A => "ROT_TWO",
        0x3B => "ROT_THREE",
        0x3C => "IMPORT_NAME",
        0x3D => "RAISE_VARARGS",
        0x3E => "SETUP_FINALLY",
        0x3F => "POP_FINALLY",
        0x40 => "POP_JUMP_IF_NONE",
        0x41 => "POP_JUMP_IF_NOT_NONE",
        0x42 => "JUMP_IF_FALSE_OR_POP",
        0x43 => "JUMP_IF_TRUE_OR_POP",
        0x44 => "JUMP_IF_NOT_NONE_OR_POP",
        0x45 => "JUMP_IF_NONE_OR_POP",
        0x46 => "PRECALL",
        0x47 => "CALL_METHOD",
        0x48 => "KW_NAMES",
        0x49 => "LOAD_NEXT",
        0x4A => "EXCEPT_MATCH",
        0x4B => "SETUP_EXCEPT",
        0x4C => "RERAISE",
        0x4D => "JUMP_UNWIND",
        0x4E => "CALL_FUNCTION_KW",
        0x4F => "LIST_EXTEND",
        0x50 => "DICT_MERGE",
        0x51 => "CALL_FUNCTION_EX",
        0x52 => "SET_EXTEND",
        0x53 => "LIST_TO_TUPLE",
        0x54 => "DICT_UPDATE",
        0x55 => "DELETE_DEREF",
        0x56 => "UNPACK_SEQUENCE",
        0x57 => "LIST_COMP_APPEND",
        0x58 => "SET_COMP_ADD",
        0x59 => "DICT_COMP_SET",
        0x5A => "LOAD_SLICE",
        _ => "UNKNOWN",
    }
}
