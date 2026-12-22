// Generated from assets/terms.toml by scripts/gen_components.py - do not edit.

pub const TERMS_VERSION: &str = "1.0.0";
pub const TERMS_EFFECTIVE: &str = "2026-12-22";

pub const TERMS_ZH: &[&str] = &[
    "Novus OS 使用条款（版本 1.0.0）",
    "1. 许可：按 GNU GPLv2 开源分发，可自由使用、修改与再分发。",
    "2. 担保：本软件按“现状”提供，不提供任何明示或默示担保。",
    "3. 责任：法律允许范围内，作者不对使用造成的损失承担责任。",
    "4. 安装：会重建分区表并永久清除目标磁盘上的全部数据。",
    "5. 备份：安装前请备份重要文件，并连接稳定电源。",
    "6. 隐私：本机密码仅以加盐哈希保存，默认不采集遥测。",
    "7. 自定义：发行方可在 components.toml 覆盖版本与自定义内容。",
    "8. 硬件：仅在支持的硬件运行；限制见硬件适配矩阵与已知问题。",
    "9. 版权：第三方组件与字体按各自许可证分发，见 LICENSE 与 SBOM。",
    "10. 接受：勾选即表示已阅读并接受以上条款；否则请勿继续。",
    "本条款非法律意见；与适用法律冲突时，以适用法律为准。",
];

pub const TERMS_EN: &[&str] = &[
    "Novus OS Terms of Use (version 1.0.0)",
    "1. Licence: distributed under GNU GPLv2; use, modify and redistribute freely.",
    "2. Warranty: provided as-is, without warranty of any kind.",
    "3. Liability: to the extent allowed by law, authors are not liable for damages.",
    "4. Installation rebuilds the partition table and erases all target-disk data.",
    "5. Back up your files and connect to stable power before installing.",
    "6. Privacy: local passwords are salted hashes; telemetry is off by default.",
    "7. Custom: distributors may override versions and custom content in components.toml.",
    "8. Hardware: run on supported hardware; see the HCL and Known Issues.",
    "9. Copyright: third parties follow their own licences; see LICENSE and SBOM.",
    "10. Acceptance: ticking the box means you accept these terms; do not continue otherwise.",
    "Not legal advice; where these conflict with applicable law, the law prevails.",
];

pub const TERMS_COUNT: usize = TERMS_ZH.len();

pub fn lines(lang: u32) -> &'static [&'static str] {
    if lang == 1 { TERMS_EN } else { TERMS_ZH }
}
