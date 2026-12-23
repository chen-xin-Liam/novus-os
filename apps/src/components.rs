// Generated from components.toml by scripts/gen_components.py - do not edit.

#[derive(Clone, Copy)]
pub struct Component {
    pub id: &'static str,
    pub kind: &'static str,
    pub version: &'static str,
    pub custom: &'static str,
    pub enabled: bool,
}

pub const OS_VERSION: &str = "1.6.0";
pub const TERMS_VERSION: &str = "1.0.0";
pub const TERMS_EFFECTIVE: &str = "2026-12-22";

pub const COMPONENTS: &[Component] = &[
    Component { id: "kernel", kind: "c", version: "1.6.0", custom: "", enabled: true },
    Component { id: "arch", kind: "c", version: "1.6.0", custom: "", enabled: true },
    Component { id: "graphics", kind: "c", version: "1.6.0", custom: "", enabled: true },
    Component { id: "novus-wm", kind: "c", version: "1.6.0", custom: "", enabled: true },
    Component { id: "novusfs", kind: "c", version: "3.0.0", custom: "", enabled: true },
    Component { id: "vfs", kind: "c", version: "1.6.0", custom: "", enabled: true },
    Component { id: "security", kind: "c", version: "1.6.0", custom: "", enabled: true },
    Component { id: "novus-apps", kind: "rust", version: "1.6.0", custom: "", enabled: true },
    Component { id: "novuslib-rs", kind: "rust", version: "0.1.0", custom: "", enabled: true },
    Component { id: "cppcc", kind: "rust", version: "0.1.0", custom: "", enabled: true },
    Component { id: "novusd", kind: "rust", version: "0.1.0", custom: "", enabled: true },
    Component { id: "nkmgen", kind: "rust", version: "0.1.0", custom: "", enabled: true },
    Component { id: "novupkg", kind: "rust", version: "0.1.0", custom: "", enabled: true },
];

pub fn version(id: &str) -> Option<&'static str> {
    COMPONENTS.iter().find(|c| c.id == id).map(|c| c.version)
}

pub fn custom(id: &str) -> Option<&'static str> {
    COMPONENTS.iter().find(|c| c.id == id).map(|c| c.custom)
}

pub fn enabled(id: &str) -> bool {
    COMPONENTS.iter().any(|c| c.id == id && c.enabled)
}
