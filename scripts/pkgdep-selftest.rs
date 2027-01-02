// Host regression test for the software package dependency resolver.
// Compiles apps/src/pkgdep.rs directly with the host rustc.

#[path = "../apps/src/pkgdep.rs"]
mod pkgdep;

use pkgdep::*;
use std::string::String;

fn ok_plan(r: Result<Plan, ConflictReport>, name: &str) -> Plan {
    match r {
        Ok(p) => p,
        Err(e) => panic!("{} failed: {:?} {}", name, e.kind as u8, e.subject.as_str()),
    }
}

static mut CHECKS: u32 = 0;
static mut FAILS: u32 = 0;

fn check(name: &str, cond: bool) {
    unsafe {
        CHECKS += 1;
        if !cond {
            FAILS += 1;
            println!("FAIL {}", name);
        }
    }
}

fn v(s: &str) -> Version {
    Version::parse(s).expect("valid version")
}

fn dep(s: &str) -> Dependency {
    parse_package_spec(s).expect("valid package spec")
}

fn catalog(index: &str) -> Catalog {
    let mut c = Catalog::new();
    let n = c.parse_index(index);
    assert!(n > 0, "catalog parse added 0 packages");
    c
}

fn plan_names(plan: &Plan) -> Vec<(String, String)> {
    plan.items()
        .iter()
        .map(|i| (i.name.as_str().to_string(), i.version.as_str().to_string()))
        .collect()
}

fn conflict_reqs(rep: &ConflictReport) -> Vec<(String, String)> {
    rep.reqs[..rep.req_len as usize]
        .iter()
        .map(|r| {
            let mut s = String::new();
            s.push_str(r.requester.as_str());
            s.push(':');
            s.push_str(r.cons.op_str());
            s.push_str(r.cons.ver.as_str());
            (s.clone(), r.cons.ver.as_str().to_string())
        })
        .collect()
}

fn main() {
    // ---- version parsing and ordering ------------------------------------
    check("ver.parse_basic", v("1.2.3").as_str() == "1.2.3");
    check("ver.parse_short", v("2") == v("2.0.0.0"));
    check("ver.numeric_not_lexical", v("1.10.0") > v("1.2.9"));
    check("ver.prerelease_lt_release", v("1.2.3-beta") < v("1.2.3"));
    check("ver.build_ignored", v("1.2.3+abc") == v("1.2.3+xyz"));
    check("ver.bad_empty", Version::parse("").is_none());
    check("ver.bad_text", Version::parse("abc").is_none());
    check("ver.bad_segment", Version::parse("1..2").is_none());
    check("ver.bad_trailing_dot", Version::parse("1.2.").is_none());
    check("ver.bad_huge", Version::parse("99999999999999999999").is_none());

    // ---- constraints -----------------------------------------------------
    let ge12 = Constraint { op: CondOp::Ge, ver: v("1.2.0") };
    check("cons.ge_yes", ge12.matches(&v("1.2.0")));
    check("cons.ge_newer", ge12.matches(&v("1.10.0")));
    check("cons.ge_no", !ge12.matches(&v("1.1.9")));
    let lt2 = Constraint { op: CondOp::Lt, ver: v("2.0") };
    check("cons.lt_yes", lt2.matches(&v("1.9")));
    check("cons.lt_no", !lt2.matches(&v("2.0")));
    check("cons.any", Constraint::any().matches(&v("0.0.1")));
    check("cons.ne", Constraint { op: CondOp::Ne, ver: v("1.0") }.matches(&v("1.1")));

    // ---- dependency expressions -----------------------------------------
    let mut deps = [Dependency { name: Text::new(), cons: Constraint::any() }; MAX_DEPS];
    let mut n = 0usize;
    check("dep.parse_space", parse_dependency_expr("libfoo >= 1.2.0", &mut deps, &mut n));
    check("dep.parse_space_fields", n == 1 && deps[0].name.as_str() == "libfoo" && deps[0].cons.op == CondOp::Ge && deps[0].cons.ver == v("1.2.0"));
    n = 0;
    check("dep.parse_tight", parse_dependency_expr("libfoo>=1.2.0", &mut deps, &mut n) && n == 1);
    n = 0;
    check("dep.parse_parens", parse_dependency_expr("libfoo (>= 1.0.0)", &mut deps, &mut n) && n == 1 && deps[0].cons.op == CondOp::Ge);
    n = 0;
    check("dep.parse_range", parse_dependency_expr("libfoo>=1.0,<2.0", &mut deps, &mut n) && n == 2 && deps[0].name == deps[1].name && deps[1].cons.op == CondOp::Lt);
    n = 0;
    check("dep.parse_any", parse_dependency_expr("libruntime", &mut deps, &mut n) && n == 1 && deps[0].cons.op == CondOp::Any);
    n = 0;
    check("dep.reject_bad", !parse_dependency_expr("bad name >= 1", &mut deps, &mut n));
    check("dep.reject_missing_ver", {
        n = 0;
        !parse_dependency_expr("libfoo >= ", &mut deps, &mut n)
    });

    check("spec.plain", dep("novus-wm").cons.op == CondOp::Any);
    let spec = dep("novus-wm>=1.2.0");
    check("spec.op", spec.name.as_str() == "novus-wm" && spec.cons.op == CondOp::Ge && spec.cons.ver == v("1.2.0"));
    let spec2 = dep("novus-wm@1.5.0");
    check("spec.at", spec2.name.as_str() == "novus-wm" && spec2.cons.op == CondOp::Eq && spec2.cons.ver == v("1.5.0"));
    check("spec.reject", parse_package_spec("bad name@1").is_none());

    // ---- manifest parsing ------------------------------------------------
    let manifest = r#"
# sample
[Package]
Name=novus-settings
Version=1.2.0
Release=3
Arch=x86_64
Summary=系统设置面板
License=GPLv2
Author=Novus Team
Category=System

[Dependencies]
Dep1=novus-wm >= 1.0.0
Dep2=libcore>=2.0,<3.0
Dep3=libruntime

[Files]
File1=/Novus/bin/novus-settings.nuc
"#;
    let rec = parse_manifest(manifest).expect("manifest");
    check("manifest.name", rec.name.as_str() == "novus-settings");
    check("manifest.version", rec.version == v("1.2.0"));
    check("manifest.release", rec.release == 3);
    check("manifest.arch", rec.arch.as_str() == "x86_64");
    check("manifest.summary_utf8", rec.summary.as_str() == "系统设置面板");
    check("manifest.dep_count", rec.dep_count == 4);
    check("manifest.dep0", rec.deps[0].name.as_str() == "novus-wm" && rec.deps[0].cons.op == CondOp::Ge);
    check("manifest.dep_range_lo", rec.deps[1].name.as_str() == "libcore" && rec.deps[1].cons.op == CondOp::Ge);
    check("manifest.dep_range_hi", rec.deps[2].name.as_str() == "libcore" && rec.deps[2].cons.op == CondOp::Lt && rec.deps[2].cons.ver == v("3.0"));
    check("manifest.dep_any", rec.deps[3].name.as_str() == "libruntime" && rec.deps[3].cons.op == CondOp::Any);
    check("manifest.missing_name", parse_manifest("[Package]\nVersion=1.0\n").is_none());
    check("manifest.missing_version", parse_manifest("[Package]\nName=x\n").is_none());
    check("manifest.bad_dep", parse_manifest("[Package]\nName=x\nVersion=1.0\n[Dependencies]\nDep1=bad name\n").is_none());

    // ---- repository index ------------------------------------------------
    let index = r#"
[Package]
Name=libcore
Version=1.5.0
Release=1
Arch=x86_64
File=libcore-1.5.0.nup
Summary=Core runtime 1.5

[Package]
Name=libcore
Version=2.1.0
Release=2
Arch=x86_64
File=libcore-2.1.0.nup
Summary=Core runtime 2.1

[Package]
Name=libui
Version=1.0.0
Release=1
Arch=x86_64
File=libui-1.0.0.nup

[Dependencies]
Dep1=libcore >= 2.0.0

[Package]
Name=app
Version=2.0.0
Release=1
Arch=x86_64
File=app-2.0.0.nup

[Dependencies]
Dep1=libui >= 1.0.0
"#;
    let c = catalog(index);
    check("index.count", c.len == 4);
    check("index.file_field", c.recs[1].filename.as_str() == "libcore-2.1.0.nup");
    check("index.dep_linked", c.recs[2].deps[0].name.as_str() == "libcore");
    check("index.highest", c.find_highest("libcore").map(|i| c.recs[i].version == v("2.1.0")).unwrap_or(false));
    check("index.exact_release", c.recs[1].release == 2);

    // ---- resolver: transitive dependencies, latest compatible -------------
    let res = resolve(&c, &[], &[dep("app")], &[]);
    let plan = res.unwrap_or_else(|_| panic!("app resolves"));
    let names = plan_names(&plan);
    check("resolve.transitive_count", plan.len == 3);
    check("resolve.order_core_first", names[0] == ("libcore".into(), "2.1.0".into()));
    check("resolve.order_ui_second", names[1] == ("libui".into(), "1.0.0".into()));
    check("resolve.order_app_last", names[2] == ("app".into(), "2.0.0".into()));
    check("resolve.rec_index", plan.items()[0].rec_index == 1 && plan.items()[2].rec_index == 3);

    // ---- already installed dependency is kept ---------------------------
    let inst_core = [InstalledPkg { name: Text::from_str("libcore").unwrap(), version: v("2.1.0") }];
    let plan = resolve(&c, &inst_core, &[dep("app")], &[]).unwrap_or_else(|_| panic!("app with installed core"));
    check("resolve.kept_core", plan.len == 2);
    check("resolve.kept_count_exact", plan.kept_installed == 1);

    // ---- constraint forces upgrade of installed package ------------------
    let inst_old = [InstalledPkg { name: Text::from_str("libcore").unwrap(), version: v("1.5.0") }];
    let plan = resolve(&c, &inst_old, &[dep("app")], &[]).unwrap_or_else(|_| panic!("upgrade core"));
    let names = plan_names(&plan);
    check("resolve.upgrade_present", plan.len == 3 && names[0] == ("libcore".into(), "2.1.0".into()));
    check("resolve.upgrade_previous", plan.items()[0].is_upgrade() && plan.items()[0].previous == Some(v("1.5.0")));

    // ---- explicit pin blocks unsuitable version --------------------------
    let pin = [Pin { name: Text::from_str("libcore").unwrap(), version: v("1.5.0") }];
    let err = resolve(&c, &[], &[dep("app")], &pin).err().expect("pin conflict");
    check("pin.conflict_subject", err.subject.as_str() == "libcore" && err.kind == ConflictKind::NoMatchingVersion);
    let pin_ok = [Pin { name: Text::from_str("libcore").unwrap(), version: v("2.1.0") }];
    check("pin.ok", resolve(&c, &[], &[dep("app")], &pin_ok).is_ok());

    // ---- version conflict between two roots ------------------------------
    let index2 = r#"
[Package]
Name=libcore
Version=1.5.0
Release=1
Arch=x86_64
File=libcore-1.5.0.nup

[Package]
Name=libcore
Version=2.1.0
Release=1
Arch=x86_64
File=libcore-2.1.0.nup

[Package]
Name=newapp
Version=1.0.0
Release=1
Arch=x86_64
File=newapp-1.0.0.nup
[Dependencies]
Dep1=libcore >= 2.0.0

[Package]
Name=legacyapp
Version=1.0.0
Release=1
Arch=x86_64
File=legacyapp-1.0.0.nup
[Dependencies]
Dep1=libcore < 2.0.0
"#;
    let c2 = catalog(index2);
    let err = resolve(&c2, &[], &[dep("newapp"), dep("legacyapp")], &[]).err().expect("conflict");
    check("conflict.kind", err.kind == ConflictKind::NoMatchingVersion);
    check("conflict.subject", err.subject.as_str() == "libcore");
    check("conflict.req_count", err.req_len == 2);
    let reqs = conflict_reqs(&err);
    check("conflict.req_newapp", reqs.iter().any(|(a, _)| a == "newapp:>=2.0.0"));
    check("conflict.req_legacy", reqs.iter().any(|(a, _)| a == "legacyapp:<2.0.0"));
    check("conflict.available", err.avail_len == 2);
    check("conflict.installed_none", err.installed.is_none());
    let sug = err.suggestions(&c2);
    check("conflict.suggest_count", sug.len >= 2);
    let drop_keep_new = sug.items().iter().any(|s| s.kind == SuggestionKind::DropRoot && s.pkg.as_str() == "newapp" && s.other.as_str() == "legacyapp");
    let drop_keep_old = sug.items().iter().any(|s| s.kind == SuggestionKind::DropRoot && s.pkg.as_str() == "legacyapp" && s.other.as_str() == "newapp");
    check("conflict.suggest_drop_legacy", drop_keep_new);
    check("conflict.suggest_drop_new", drop_keep_old);
    // The suggested command for keeping newapp must actulally resolve.
    check("conflict.drop_fixes", resolve(&c2, &[], &[dep("newapp")], &[]).is_ok());

    // ---- backtracking picks an older requester version --------------------
    let index3 = r#"
[Package]
Name=libcore
Version=1.5.0
Release=1
Arch=x86_64
File=libcore-1.5.0.nup

[Package]
Name=libcore
Version=2.1.0
Release=1
Arch=x86_64
File=libcore-2.1.0.nup

[Package]
Name=foo
Version=1.0.0
Release=1
Arch=x86_64
File=foo-1.0.0.nup
[Dependencies]
Dep1=libcore < 2.0

[Package]
Name=foo
Version=2.0.0
Release=1
Arch=x86_64
File=foo-2.0.0.nup
[Dependencies]
Dep1=libcore >= 2.0

[Package]
Name=bar
Version=1.0.0
Release=1
Arch=x86_64
File=bar-1.0.0.nup
[Dependencies]
Dep1=libcore < 2.0
"#;
    let c3 = catalog(index3);
    let plan = resolve(&c3, &[], &[dep("foo"), dep("bar")], &[]).unwrap_or_else(|_| panic!("backtrack foo 2 -> 1"));
    let names = plan_names(&plan);
    check("backtrack.picks_foo_1", names.iter().any(|(n, ver)| n == "foo" && ver == "1.0.0"));
    check("backtrack.picks_core_1", names.iter().any(|(n, ver)| n == "libcore" && ver == "1.5.0"));

    // ---- transitive conflict report + requester suggestion ---------------
    let index4 = r#"
[Package]
Name=libcore
Version=1.5.0
Release=1
Arch=x86_64
File=libcore-1.5.0.nup

[Package]
Name=appx
Version=1.0.0
Release=1
Arch=x86_64
File=appx-1.0.0.nup
[Dependencies]
Dep1=libcore >= 2.0

[Package]
Name=appy
Version=1.0.0
Release=1
Arch=x86_64
File=appy-1.0.0.nup
[Dependencies]
Dep1=libcore < 2.0
"#;
    let c4 = catalog(index4);
    let err = resolve(&c4, &[], &[dep("appx"), dep("appy")], &[]).err().expect("conflict");
    let reqs = conflict_reqs(&err);
    check("conflict.transitive_req_appx", reqs.iter().any(|(a, _)| a == "appx:>=2.0"));
    check("conflict.transitive_req_appy", reqs.iter().any(|(a, _)| a == "appy:<2.0"));

    // ---- missing package -------------------------------------------------
    let err = resolve(&c, &[], &[dep("ghost")], &[]).err().expect("missing");
    check("missing.kind", err.kind == ConflictKind::MissingPackage && err.subject.as_str() == "ghost");

    // ---- dependency cycle ------------------------------------------------
    let index5 = r#"
[Package]
Name=a
Version=1.0.0
Release=1
Arch=x86_64
File=a-1.0.0.nup
[Dependencies]
Dep1=b

[Package]
Name=b
Version=1.0.0
Release=1
Arch=x86_64
File=b-1.0.0.nup
[Dependencies]
Dep1=a
"#;
    let c5 = catalog(index5);
    let err = resolve(&c5, &[], &[dep("a")], &[]).err().expect("cycle");
    check("cycle.kind", err.kind == ConflictKind::DependencyCycle);
    check("cycle.has_nodes", err.cycle_len >= 2 && err.cycle[0].as_str() == "a" && err.cycle[1].as_str() == "b");

    // ---- installed package conflict is not silently downgraded -----------
    let index6 = r#"
[Package]
Name=libcore
Version=1.5.0
Release=1
Arch=x86_64
File=libcore-1.5.0.nup

[Package]
Name=libcore
Version=2.1.0
Release=1
Arch=x86_64
File=libcore-2.1.0.nup

[Package]
Name=oldapp
Version=1.0.0
Release=1
Arch=x86_64
File=oldapp-1.0.0.nup
[Dependencies]
Dep1=libcore < 2.0
"#;
    let c6 = catalog(index6);
    let inst_new = [InstalledPkg { name: Text::from_str("libcore").unwrap(), version: v("2.1.0") }];
    let err = resolve(&c6, &inst_new, &[dep("oldapp")], &[]).err().expect("installed conflict");
    check("installed_conflict.kind", err.kind == ConflictKind::NoMatchingVersion);
    check("installed_conflict.version", err.installed == Some(v("2.1.0")));
    check("installed_conflict.available_only_old", err.avail_len == 2);
    let sug = err.suggestions(&c6);
    check("installed_conflict.suggest_remove", sug.items().iter().any(|s| s.kind == SuggestionKind::RemoveInstalled && s.pkg.as_str() == "libcore"));

    // ---- provider switch suggestion --------------------------------------
    let index7 = r#"
[Package]
Name=libcore
Version=1.5.0
Release=1
Arch=x86_64
File=libcore-1.5.0.nup

[Package]
Name=libcore
Version=2.1.0
Release=1
Arch=x86_64
File=libcore-2.1.0.nup

[Package]
Name=provider
Version=1.0.0
Release=1
Arch=x86_64
File=provider-1.0.0.nup
[Dependencies]
Dep1=libcore >= 2.0

[Package]
Name=provider
Version=2.0.0
Release=1
Arch=x86_64
File=provider-2.0.0.nup
[Dependencies]
Dep1=libcore < 2.0

[Package]
Name=consumer
Version=1.0.0
Release=1
Arch=x86_64
File=consumer-1.0.0.nup
[Dependencies]
Dep1=libcore < 2.0
"#;
    let c7 = catalog(index7);
    // provider highest 2.0 conflicts with root requirement provider>=1.0? both satisfy; resolver backtracks to provider 2.0? Actually provider@2 requires libcore<2 compatible with consumer; succeeds.
    let err = resolve(&c7, &[], &[dep("provider@1.0.0"), dep("consumer")], &[]).err().expect("pin conflict");
    check("provider_suggest.subject", err.subject.as_str() == "libcore");
    let sug = err.suggestions(&c7);
    let change = sug.items().iter().find(|s| s.kind == SuggestionKind::ChangeRequester);
    check("provider_suggest.found", change.is_some());
    if let Some(s) = change {
        check("provider_suggest.to_v2", s.pkg.as_str() == "provider" && s.version == v("2.0.0"));
    }

    // ---- installed dependency graph reconciles ----------------------------
    let index8 = r#"
[Package]
Name=libx
Version=1.0.0
Release=1
Arch=x86_64
File=libx-1.0.0.nup

[Package]
Name=libx
Version=2.0.0
Release=1
Arch=x86_64
File=libx-2.0.0.nup

[Package]
Name=app
Version=1.0.0
Release=1
Arch=x86_64
File=app-1.0.0.nup
[Dependencies]
Dep1=libx >= 2.0
"#;
    let c8 = catalog(index8);
    let inst = [
        InstalledPkg { name: Text::from_str("app").unwrap(), version: v("1.0.0") },
        InstalledPkg { name: Text::from_str("libx").unwrap(), version: v("2.0.0") },
    ];
    let plan = resolve(&c8, &inst, &[dep("app")], &[]).unwrap_or_else(|_| panic!("all installed satisfies"));
    check("installed.all_kept", plan.len == 0 && plan.kept_installed == 2);

    unsafe {
        println!("pkgdep-selftest: {} checks, {} failures", CHECKS, FAILS);
        if FAILS != 0 {
            std::process::exit(1);
        }
    }
}
