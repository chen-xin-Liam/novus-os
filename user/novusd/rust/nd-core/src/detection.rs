use crate::types::{Detection, ScanResult, Verdict};

pub fn combine(
    hits: &[ScanResult],
    heuristic_score: u32,
    fuzzy: Option<(u32, u32)>,
    mut base: Detection,
) -> Detection {
    let mut max_conf = 0u32;
    let mut best_rule = 0i32;
    let mut verdict = Verdict::Clean;
    for h in hits {
        let v = Verdict::from_i32(h.verdict);
        if h.confidence > max_conf {
            max_conf = h.confidence;
            best_rule = h.rule_id;
        }
        if v == Verdict::Malicious {
            verdict = Verdict::Malicious;
        } else if v == Verdict::Suspicious && verdict != Verdict::Malicious {
            verdict = Verdict::Suspicious;
        }
    }

    if let Some((id, pct)) = fuzzy {
        if pct >= 80 {
            base.fuzzy_match = true;
            if pct > max_conf && verdict == Verdict::Clean {
                max_conf = pct;
                best_rule = id as i32;
            } else if best_rule == 0 {
                best_rule = id as i32;
                max_conf = max_conf.max(pct);
            }
            /* A very close variant digest, or a close variant with enough
             * suspicious API/obfuscation signals, is promoted to Malicious.
             * This is what catches byte-mutated samples that no exact
             * signature matches. */
            if pct >= 90 || (pct >= 80 && heuristic_score >= 40) {
                if verdict != Verdict::Malicious {
                    verdict = Verdict::Malicious;
                }
            } else if verdict == Verdict::Clean {
                verdict = Verdict::Suspicious;
            }
        }
    }
    if verdict == Verdict::Clean && heuristic_score >= 70 {
        verdict = Verdict::Suspicious;
        max_conf = max_conf.max(heuristic_score);
    }

    base.verdict = verdict;
    base.confidence = max_conf;
    if best_rule != 0 {
        base.rule_id = best_rule;
    }
    base.heuristic_score = heuristic_score;
    base
}

pub fn is_malicious(v: Verdict) -> bool {
    v == Verdict::Malicious
}
