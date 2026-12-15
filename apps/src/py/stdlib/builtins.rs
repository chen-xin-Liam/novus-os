//! nus-python - builtin name table.
//!
//! These names get pushed as `LOAD_NAME` / `IMPORT_NAME` targets when the
//! compiler sees bare identifiers like `print` or `len`. The C VM owns the
//! actual implementation; the Rust side only needs the list.

#![allow(dead_code)]

pub const BUILTIN_NAMES: &[&[u8]] = &[
    b"print", b"range", b"len", b"str", b"int", b"float", b"bool",
    b"list", b"tuple", b"dict", b"set", b"max", b"min", b"sum",
    b"abs", b"round", b"sorted", b"enumerate", b"zip", b"map", b"filter",
    b"reversed", b"all", b"any", b"isinstance", b"type", b"callable",
    /* `pow` and `divmod` were in neither list: the operators they wrap had
     * existed all along, but the names did not resolve, so any script using
     * them died with NameError on the first call. */
    b"pow", b"divmod",
    b"id", b"hash", b"chr", b"ord", b"repr", b"input", b"compile",
    b"open", b"import", b"True", b"False", b"None",
];
