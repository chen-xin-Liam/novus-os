use nd_core::builtin;
use nd_core::ffi::{sha256, Engine};
use nd_core::online::{build_query, parse_response, parse_url};
use nd_core::scanner::scan_buffer;
use nd_core::signature::SigDb;
use nd_core::types::Verdict;
use nd_core::util::sha256 as sha256_util;

fn engine_with_builtin() -> Engine {
    let mut db = vec![0u8; nd_core::signature::MAX_DB_BYTES];
    let n = builtin::build_db(&mut db);
    let parsed = SigDb::parse(&db[..n]).unwrap();
    let mut expanded = vec![0u8; nd_core::signature::MAX_DB_BYTES];
    let en = parsed.expanded(&mut expanded).unwrap();
    let mut engine = Engine::new().unwrap();
    engine.load_db(&expanded[..en]).unwrap();
    engine
}

#[test]
fn mutated_eicar_matches_variant_family() {
    let mut engine = engine_with_builtin();
    let variants = builtin::build_variants();
    let mut mutated = builtin::EICAR.to_vec();
    for b in &mut mutated {
        if *b == b'4' {
            *b = b'5';
            break;
        }
    }
    let d = scan_buffer(&mut engine, &mutated, &variants, 9);
    assert_eq!(d.verdict, Verdict::Malicious, "mutated EICAR must be caught by fuzzy family");
    assert!(d.fuzzy_match);
    assert_eq!(d.rule_id, 9001);
    assert!(d.confidence >= 90);

    let clean = scan_buffer(&mut engine, b"just a harmless text document", &variants, 3);
    assert_eq!(clean.verdict, Verdict::Clean);
}

#[test]
fn obfuscated_script_scores_suspicious() {
    let mut engine = engine_with_builtin();
    let variants = builtin::build_variants();
    let sample = b"MZ\x90\x00powershell -enc AAAA VirtualAlloc CreateRemoteThread WriteProcessMemory fromCharCode eval(base64)";
    let d = scan_buffer(&mut engine, sample, &variants, 5);
    assert_ne!(d.verdict, Verdict::Clean);
    assert!(d.heuristic_score >= 60);
}

#[test]
fn streaming_sha256_matches_oneshot() {
    let data: Vec<u8> = (0u32..1000).map(|i| (i * 37 % 251) as u8).collect();
    let expected = sha256(&data);
    let mut hasher = sha256_util::Sha256::new();
    hasher.update(&data[..7]);
    hasher.update(&data[7..513]);
    hasher.update(&data[513..]);
    assert_eq!(hasher.finish(), expected);
    let mut hex = [0u8; 64];
    sha256_util::hex(&expected, &mut hex);
    let mut back = [0u8; 32];
    for i in 0..32 {
        let hi = (hex[i * 2] as char).to_digit(16).unwrap() as u8;
        let lo = (hex[i * 2 + 1] as char).to_digit(16).unwrap() as u8;
        back[i] = (hi << 4) | lo;
    }
    assert_eq!(back, expected);
    assert_eq!(sha256_util::Sha256::new().finish(), sha256(b""));
}

#[test]
fn online_protocol_roundtrip() {
    let hex = [b'a'; 64];
    let mut url = [0u8; 256];
    let n = build_query(b"http://10.0.2.2:8000/scan", &hex, 68, 16, 4, &mut url).unwrap();
    let s = std::str::from_utf8(&url[..n]).unwrap();
    assert!(s.starts_with("http://10.0.2.2:8000/scan?sha256="));
    assert!(s.contains("&size=68&h=16&v=4"));

    let kv = b"HTTP/1.1 200 OK\r\nContent-Type: text/plain\r\n\r\nverdict=malicious\nrule=9001\nconfidence=96\n";
    let v = parse_response(kv).unwrap();
    assert_eq!(v.verdict, Verdict::Malicious);
    assert_eq!(v.rule_id, 9001);
    assert_eq!(v.confidence, 96);

    let json = b"HTTP/1.1 200 OK\r\n\r\n{\"verdict\":\"clean\",\"rule\":0,\"confidence\":0}";
    assert_eq!(parse_response(json).unwrap().verdict, Verdict::Clean);
    let bad = b"HTTP/1.1 500 Server Error\r\n\r\nverdict=clean";
    assert!(parse_response(bad).is_err());

    let mut host = [0u8; 128];
    let mut path = [0u8; 192];
    let (port, tls) = parse_url(b"https://example.test:8443/scan?x=1", &mut host, &mut path).unwrap();
    assert_eq!(port, 8443);
    assert!(tls);
    assert_eq!(&host[..12], b"example.test");
    assert_eq!(&path[..9], b"/scan?x=1");
}
