> 中文版本：[../../TERMS.md](../../TERMS.md) · [Index](INDEX.md)
> Version: 1.0.0 | Effective: 2026-12-22 | Applies to: Novus OS 1.6.0 and later
> Source: `assets/terms.toml` (the clauses shown in the installer and first-boot wizard are generated from it)

# Novus OS Terms of Use

Welcome to Novus OS. These terms describe the distribution licence, warranty and liability, installation and data, privacy, custom content, and acceptance. The installer (`setup`) and the first-boot wizard (`oobe`) both show the same bilingual terms before writing a disk or creating an account; you must tick the acceptance box to continue.

## 1. Licence

Novus OS is distributed as free software under the GNU General Public License version 2 (GPLv2). You may use, study, modify and redistribute it, with all the rights GPLv2 grants, subject to its obligations. The full licence text is in [LICENSE](../../LICENSE) and [COPYING](../../COPYING). The GPLv2 section 10 additional permission for closed-source drivers is in [DRIVER-LICENSE.md](DRIVER-LICENSE.md).

## 2. Warranty

This software is provided as-is, without warranty of any kind, express or implied, including but not limited to the implied warranties of merchantability, fitness for a particular purpose and non-infringement. The software may contain defects and is not guaranteed to run without fault on any particular hardware or environment.

## 3. Liability

To the maximum extent permitted by applicable law, the copyright holders and contributors are not liable for any direct, indirect, incidental, special or consequential damages arising out of the use or inability to use this software, including but not limited to loss of data, business interruption or hardware damage.

## 4. Installation and data

Installation rebuilds the target disk's partition table (GPT), writes the EFI System Partition (ESP) and the NovusFS system partition, and **permanently erases all data on the target disk**. Back up any files you wish to keep before installing, and connect to stable power. When it finishes you must reboot from the new disk.

## 5. Backup and power

Make sure your important files are backed up and that power remains stable during installation and system updates. The project gives no warranty for data loss caused by missing backups or power interruption.

## 6. Privacy

Local account passwords are stored only as salted hashes on the local machine and never in plain text. Telemetry is off by default and no remote debug port is enabled by default; diagnostics and error reporting are opt-in. See [SECURITY.md](SECURITY.md).

## 7. Custom content and component versions

Distributors and integrators may specify versions, enabled flags and custom content per C and Rust component in `components.toml` at the repository root, and maintain these terms in `assets/terms.toml`. `scripts/gen_components.py` generates the kernel and user-space component tables and the in-product terms text together. A change to the terms version invalidates prior acceptance so the new text is shown again. Custom content must not violate GPLv2 or applicable law, and must not impersonate an official release.

## 8. Hardware support

Novus OS supports pure UEFI (GPT + ESP) boot only; Legacy BIOS / CSM is not supported. Run only on supported hardware. Supported, partially supported and unsupported devices, experimental drivers and known limitations are listed in the [hardware compatibility matrix](../硬件适配矩阵.md) and [Known Issues](../已知问题.md).

## 9. Third-party copyright

Third-party components, fonts, icons, wallpapers and sounds are distributed under their own licences, unaffected by these terms. Licence notices and the software bill of materials (SBOM) accompany the release; see [LICENSE](../../LICENSE), [DRIVER-LICENSE.md](DRIVER-LICENSE.md) and [INDEX.md](INDEX.md).

## 10. Acceptance

Continuing with installation or finishing first-boot setup means you have read and accept these terms; if you do not agree, do not continue or create an account. The installer's acceptance is written to `/Novus/kernel/core/terms.cfg` on the new system, and the first-boot wizard's acceptance gates account creation.

## Additional clauses

These terms are not legal advice; where they conflict with applicable law, the law prevails. Where these terms disagree with the implementation, the source code and frozen specifications win. The terms version is the `version` field in `assets/terms.toml`, currently 1.0.0, matching `[release].terms_version` in `components.toml`.
