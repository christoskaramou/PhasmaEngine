use std::collections::{HashMap, HashSet};

pub const EXTENSION_NAME: &str = "subgroup_size_control";
pub const SYNTH_PREFIX: &str = "_pe_ssc_";

#[derive(Clone, Debug)]
pub struct SubgroupSizeAttrEntry {
    pub ep_name: String,
    pub synth_name: String,
}

#[derive(Clone, Debug, Default)]
pub struct SubgroupSizeContext {
    pub entries: Vec<SubgroupSizeAttrEntry>,
    pub synthetic_override_names: HashSet<String>,
}

impl SubgroupSizeContext {
    pub fn is_synthetic_override(&self, name: &str) -> bool {
        self.synthetic_override_names.contains(name)
    }
}

#[derive(Clone, Debug)]
pub struct EntrySubgroupSize {
    pub synth_name: String,
    pub const_value: u32,
    pub is_override_expr: bool,
    pub referenced_overrides: Vec<String>,
}

#[derive(Clone, Debug, Default)]
pub struct SubgroupSizeMeta {
    pub entries: HashMap<String, EntrySubgroupSize>,
}

impl SubgroupSizeMeta {
    pub fn entry_for(&self, ep_name: &str) -> Option<&EntrySubgroupSize> {
        self.entries.get(ep_name)
    }

    pub fn ep_uses_override(&self, ep_name: &str, override_name: &str) -> bool {
        self.entries.get(ep_name).is_some_and(|entry| {
            entry
                .referenced_overrides
                .iter()
                .any(|name| name == override_name)
        })
    }
}

fn wgsl_error(message: &str) -> crate::WgslMessage {
    crate::WgslMessage {
        r#type: "error".to_string(),
        message: message.to_string(),
        line_num: 0,
        line_pos: 0,
        offset: 0,
        length: 0,
    }
}

fn is_ident_start_char(ch: char) -> bool {
    ch == '_' || unicode_ident::is_xid_start(ch)
}

fn is_ident_continue_char(ch: char) -> bool {
    ch == '_' || unicode_ident::is_xid_continue(ch)
}

fn next_char_pos(s: &str, i: usize) -> usize {
    if i >= s.len() {
        return s.len();
    }
    if s.as_bytes()[i] < 0x80 {
        i + 1
    } else {
        i + s[i..].chars().next().map_or(1, char::len_utf8)
    }
}

fn read_ident(scan: &str, pos: usize) -> Option<(&str, usize)> {
    let rest = scan.get(pos..)?;
    let mut chars = rest.char_indices();
    let (_, first) = chars.next()?;
    if !is_ident_start_char(first) {
        return None;
    }

    let mut end = pos + first.len_utf8();
    for (rel_idx, ch) in chars {
        if !is_ident_continue_char(ch) {
            break;
        }
        end = pos + rel_idx + ch.len_utf8();
    }

    Some((&scan[pos..end], end))
}

fn prev_ident_before(s: &str, idx: usize) -> Option<&str> {
    let prev = s.get(..idx)?.trim_end_matches(crate::is_wgsl_blankspace);
    let last_ch = prev.chars().next_back()?;
    if !is_ident_continue_char(last_ch) {
        return None;
    }

    let word_start = prev
        .char_indices()
        .rev()
        .find(|&(_, c)| !is_ident_continue_char(c))
        .map_or(0, |(pos, c)| pos + c.len_utf8());
    let word = &prev[word_start..];
    word.chars().next().filter(|&c| is_ident_start_char(c))?;
    Some(word)
}

fn allocate_synthetic_override_name(
    source: &str,
    used: &HashSet<String>,
    idx: usize,
) -> String {
    let base = format!("{SYNTH_PREFIX}{idx}");
    if !source.contains(&base) && !used.contains(&base) {
        return base;
    }

    let mut suffix = 0usize;
    loop {
        let cand = format!("{SYNTH_PREFIX}{idx}_{suffix}");
        if !source.contains(&cand) && !used.contains(&cand) {
            return cand;
        }
        suffix += 1;
    }
}

fn find_matching_paren(bytes: &[u8], open: usize) -> Option<usize> {
    if bytes.get(open) != Some(&b'(') {
        return None;
    }

    let mut depth = 0i32;
    let mut i = open;
    while i < bytes.len() {
        match bytes[i] {
            b'(' => depth += 1,
            b')' => {
                depth -= 1;
                if depth == 0 {
                    return Some(i);
                }
            }
            _ => {}
        }
        i += 1;
    }
    None
}

fn find_matching_open_paren(bytes: &[u8], close: usize) -> Option<usize> {
    if bytes.get(close) != Some(&b')') {
        return None;
    }

    let mut depth = 0i32;
    let mut i = close as isize;
    while i >= 0 {
        match bytes[i as usize] {
            b')' => depth += 1,
            b'(' => {
                depth -= 1;
                if depth == 0 {
                    return Some(i as usize);
                }
            }
            _ => {}
        }
        i -= 1;
    }
    None
}

// Parses `ident (',' ident)* ','?` within `scan[start..end]`, returning each identifier span.
fn parse_directive_ident_list(
    scan: &str,
    start: usize,
    end: usize,
) -> Option<Vec<(usize, usize)>> {
    let bytes = scan.as_bytes();
    let mut idents = Vec::new();
    let mut p = crate::skip_wgsl_blankspace(scan, start);

    let (_, first_end) = read_ident(scan, p)?;
    if first_end > end {
        return None;
    }
    idents.push((p, first_end));
    p = crate::skip_wgsl_blankspace(scan, first_end);

    while p < end {
        if bytes[p] != b',' {
            return None;
        }
        p = crate::skip_wgsl_blankspace(scan, p + 1);
        if p >= end {
            break;
        }

        let (_, next_end) = read_ident(scan, p)?;
        if next_end > end {
            return None;
        }
        idents.push((p, next_end));
        p = crate::skip_wgsl_blankspace(scan, next_end);
    }

    Some(idents)
}

// Strips `subgroup_size_control` from `enable` directives in the module directive prologue.
// Leaves directives after module declarations intact so Naga rejects misplaced enables.
fn strip_enable_in_prologue(source: &str, scan: &str) -> (Vec<u8>, bool) {
    let bytes = scan.as_bytes();
    let mut out = source.as_bytes().to_vec();
    let mut pos = crate::skip_wgsl_blankspace(scan, 0);
    let mut has_enable = false;

    while pos < bytes.len() {
        let Some((kw, kw_end)) = read_ident(scan, pos) else {
            break;
        };

        if kw == "diagnostic" {
            let open = crate::skip_wgsl_blankspace(scan, kw_end);
            let Some(close) = find_matching_paren(bytes, open) else {
                break;
            };
            let semi = crate::skip_wgsl_blankspace(scan, close + 1);
            if bytes.get(semi) != Some(&b';') {
                break;
            }
            pos = crate::skip_wgsl_blankspace(scan, semi + 1);
            continue;
        }

        if kw != "enable" && kw != "requires" {
            break;
        }

        let Some(rel_semi) = scan[kw_end..].find(';') else {
            break;
        };
        let semi = kw_end + rel_semi;
        let Some(idents) = parse_directive_ident_list(scan, kw_end, semi) else {
            break;
        };

        if kw == "enable" {
            let matches: Vec<usize> = idents
                .iter()
                .enumerate()
                .filter_map(|(idx, &(s, e))| (&scan[s..e] == EXTENSION_NAME).then_some(idx))
                .collect();

            if !matches.is_empty() {
                has_enable = true;
                if matches.len() == idents.len() {
                    crate::blank_preserving_line_breaks(source, &mut out, pos, semi + 1);
                } else {
                    for &idx in &matches {
                        let (start, end) = idents[idx];
                        let comma_after = crate::skip_wgsl_blankspace(scan, end);
                        if comma_after < semi && bytes[comma_after] == b',' {
                            crate::blank_preserving_line_breaks(
                                source,
                                &mut out,
                                start,
                                comma_after + 1,
                            );
                        } else {
                            let comma_before =
                                crate::rskip_wgsl_blankspace(scan, start).max(kw_end);
                            if comma_before > kw_end && bytes[comma_before - 1] == b',' {
                                crate::blank_preserving_line_breaks(
                                    source,
                                    &mut out,
                                    comma_before - 1,
                                    end,
                                );
                            } else {
                                crate::blank_preserving_line_breaks(source, &mut out, start, end);
                            }
                        }
                    }
                }
            }
        }

        pos = crate::skip_wgsl_blankspace(scan, semi + 1);
    }

    (out, has_enable)
}

fn find_call_template_close(s: &str, open: usize) -> Option<usize> {
    let bytes = s.as_bytes();
    if open >= bytes.len() || bytes[open] != b'<' {
        return None;
    }
    if bytes[open..].starts_with(b"<=") || bytes[open..].starts_with(b"<<") {
        return None;
    }
    if open > 0 && bytes[open - 1] == b'<' {
        return None;
    }

    let ident = prev_ident_before(s, open)?;
    if matches!(
        ident,
        "return" | "if" | "else" | "while" | "for" | "switch" | "case" | "default"
    ) {
        return None;
    }

    let mut angle_depth = 1i32;
    let mut paren_depth = 0i32;
    let mut j = open + 1;

    while j < bytes.len() {
        if bytes[j] >= 0x80 {
            j = next_char_pos(s, j);
            continue;
        }
        match bytes[j] {
            b'(' | b'[' | b'{' => paren_depth += 1,
            b')' | b']' | b'}' => {
                if paren_depth == 0 {
                    return None;
                }
                paren_depth -= 1;
            }
            _ if paren_depth == 0 => {
                if matches!(bytes[j], b';' | b':')
                    || bytes[j..].starts_with(b"&&")
                    || bytes[j..].starts_with(b"||")
                    || bytes[j..].starts_with(b"==")
                    || bytes[j..].starts_with(b"!=")
                    || bytes[j..].starts_with(b"<=")
                    || bytes[j..].starts_with(b">=")
                    || bytes[j..].starts_with(b"->")
                {
                    return None;
                }
                if bytes[j..].starts_with(b"<<") {
                    j += 2;
                    continue;
                }
                if bytes[j] == b'<' {
                    angle_depth += 1;
                } else if bytes[j] == b'>' {
                    angle_depth -= 1;
                    if angle_depth == 0 {
                        let next = crate::skip_wgsl_blankspace(s, j + 1);
                        if next < bytes.len() && bytes[next] == b'(' {
                            return Some(j);
                        }
                        return None;
                    }
                }
            }
            _ => {}
        }
        j += 1;
    }

    None
}

fn split_attribute_args(args: &str) -> Vec<&str> {
    let bytes = args.as_bytes();
    let mut parts = Vec::new();
    let mut start = 0usize;
    let mut paren = 0i32;
    let mut bracket = 0i32;
    let mut brace = 0i32;
    let mut i = 0usize;

    while i < bytes.len() {
        if bytes[i] >= 0x80 {
            i = next_char_pos(args, i);
            continue;
        }
        match bytes[i] {
            b'(' => paren += 1,
            b')' => paren -= 1,
            b'[' => bracket += 1,
            b']' => bracket -= 1,
            b'{' => brace += 1,
            b'}' => brace -= 1,
            b'<' if paren == 0 && bracket == 0 && brace == 0 => {
                if let Some(gt) = find_call_template_close(args, i) {
                    i = gt + 1;
                    continue;
                }
            }
            b',' if paren == 0 && bracket == 0 && brace == 0 => {
                parts.push(crate::trim_wgsl_blankspace(&args[start..i]));
                start = i + 1;
            }
            _ => {}
        }
        i += 1;
    }

    parts.push(crate::trim_wgsl_blankspace(&args[start..]));
    parts
}

// Walks the full attribute chain containing `[attr_start, attr_end)` to verify it attaches to
// a `fn <name>` declaration and reports whether `@compute` is in the chain.
fn inspect_fn_attribute_chain(
    scan: &str,
    attr_start: usize,
    attr_end: usize,
) -> Option<(String, bool)> {
    let bytes = scan.as_bytes();
    let mut has_compute = false;

    // Walk backwards across preceding attributes in the same chain.
    let mut back = attr_start;
    loop {
        back = crate::rskip_wgsl_blankspace(scan, back);
        if back == 0 {
            break;
        }

        let mut cursor = back;
        if bytes[cursor - 1] == b')' {
            let Some(open) = find_matching_open_paren(bytes, cursor - 1) else {
                break;
            };
            cursor = crate::rskip_wgsl_blankspace(scan, open);
        }

        let name_end = cursor;
        while let Some((ch_start, ch)) = scan[..cursor].char_indices().next_back() {
            if !is_ident_continue_char(ch) {
                break;
            }
            cursor = ch_start;
        }
        if cursor == name_end {
            break;
        }
        let name_start = cursor;

        cursor = crate::rskip_wgsl_blankspace(scan, cursor);
        if cursor == 0 || bytes[cursor - 1] != b'@' {
            break;
        }

        if &scan[name_start..name_end] == "compute" {
            has_compute = true;
        }
        back = cursor - 1;
    }

    // Walk forwards across following attributes in the same chain.
    let mut fwd = crate::skip_wgsl_blankspace(scan, attr_end);
    while fwd < bytes.len() && bytes[fwd] == b'@' {
        let name_start = crate::skip_wgsl_blankspace(scan, fwd + 1);
        let Some((name, name_end)) = read_ident(scan, name_start) else {
            return None;
        };
        if name == "compute" {
            has_compute = true;
        }

        let after_name = crate::skip_wgsl_blankspace(scan, name_end);
        if after_name < bytes.len() && bytes[after_name] == b'(' {
            let Some(close) = find_matching_paren(bytes, after_name) else {
                return None;
            };
            fwd = crate::skip_wgsl_blankspace(scan, close + 1);
        } else {
            fwd = after_name;
        }
    }

    let (kw, kw_end) = read_ident(scan, fwd)?;
    if kw != "fn" {
        return None;
    }

    let fn_name_start = crate::skip_wgsl_blankspace(scan, kw_end);
    let (fn_name, _) = read_ident(scan, fn_name_start)?;
    Some((fn_name.to_string(), has_compute))
}

pub fn preprocess_source(
    source: &str,
) -> Result<(String, SubgroupSizeContext), Vec<crate::WgslMessage>> {
    if !source.contains("subgroup_size") {
        return Ok((source.to_string(), SubgroupSizeContext::default()));
    }

    let scan = crate::mask_wgsl_comments(source);
    let (mut out_bytes, has_enable) = strip_enable_in_prologue(source, &scan);

    let bytes = scan.as_bytes();
    let mut errors: Vec<crate::WgslMessage> = Vec::new();
    let mut entries: Vec<(String, String, String)> = Vec::new();
    let mut seen_eps: HashSet<String> = HashSet::new();
    let mut synthetic_override_names: HashSet<String> = HashSet::new();

    let mut brace_depth = 0i32;
    let mut paren_depth = 0i32;
    let mut i = 0usize;

    while i < bytes.len() {
        match bytes[i] {
            b'{' => {
                brace_depth += 1;
                i += 1;
                continue;
            }
            b'}' => {
                brace_depth -= 1;
                i += 1;
                continue;
            }
            b'(' => {
                paren_depth += 1;
                i += 1;
                continue;
            }
            b')' => {
                paren_depth -= 1;
                i += 1;
                continue;
            }
            b'@' => {}
            _ => {
                i += 1;
                continue;
            }
        }

        let attr_start = i;
        let name_start = crate::skip_wgsl_blankspace(&scan, attr_start + 1);
        let Some((name, name_end)) = read_ident(&scan, name_start) else {
            i += 1;
            continue;
        };

        if name != "subgroup_size" {
            i = name_end;
            continue;
        }

        if !has_enable {
            errors.push(wgsl_error(
                "@subgroup_size requires `enable subgroup_size_control;`",
            ));
        }

        let open = crate::skip_wgsl_blankspace(&scan, name_end);
        let Some(close) = find_matching_paren(bytes, open) else {
            errors.push(wgsl_error(
                "@subgroup_size requires a single argument expression",
            ));
            i = name_end;
            continue;
        };

        let attr_end = close + 1;
        let inner = &scan[open + 1..close];
        let mut args = split_attribute_args(inner);
        if args.len() >= 2 && args.last().is_some_and(|last| last.is_empty()) {
            args.pop();
        }

        if args.len() != 1 || args[0].is_empty() {
            errors.push(wgsl_error(
                "@subgroup_size requires exactly one argument expression",
            ));
            i = attr_end;
            continue;
        }

        let expr_str = args[0].to_string();

        if brace_depth != 0 || paren_depth != 0 {
            errors.push(wgsl_error(
                "@subgroup_size is only valid on a compute shader entry point function",
            ));
            i = attr_end;
            continue;
        }

        let Some((ep_name, has_compute)) = inspect_fn_attribute_chain(&scan, attr_start, attr_end)
        else {
            errors.push(wgsl_error(
                "@subgroup_size is only valid on a compute shader entry point function",
            ));
            i = attr_end;
            continue;
        };

        if !has_compute {
            errors.push(wgsl_error(
                "@subgroup_size is only valid on a compute shader entry point function",
            ));
            i = attr_end;
            continue;
        }

        if !seen_eps.insert(ep_name.clone()) {
            errors.push(wgsl_error(
                "duplicate @subgroup_size attribute on compute entry point",
            ));
            i = attr_end;
            continue;
        }

        crate::blank_preserving_line_breaks(source, &mut out_bytes, attr_start, attr_end);
        let synth_name =
            allocate_synthetic_override_name(source, &synthetic_override_names, entries.len());
        synthetic_override_names.insert(synth_name.clone());
        entries.push((ep_name, synth_name, expr_str));
        i = attr_end;
    }

    if !errors.is_empty() {
        return Err(errors);
    }

    let mut out = String::from_utf8(out_bytes).unwrap_or_else(|_| source.to_string());
    let mut ctx_entries = Vec::with_capacity(entries.len());
    for (ep_name, synth_name, expr_str) in entries {
        out.push_str(&format!("\noverride {synth_name} = ({expr_str});\n"));
        ctx_entries.push(SubgroupSizeAttrEntry {
            ep_name,
            synth_name,
        });
    }

    Ok((
        out,
        SubgroupSizeContext {
            entries: ctx_entries,
            synthetic_override_names,
        },
    ))
}

fn collect_global_expr_overrides(
    module: &naga::Module,
    expr_h: naga::Handle<naga::Expression>,
    visited_exprs: &mut HashSet<naga::Handle<naga::Expression>>,
    visited_overrides: &mut HashSet<naga::Handle<naga::Override>>,
) {
    if !visited_exprs.insert(expr_h) {
        return;
    }

    match module.global_expressions[expr_h] {
        naga::Expression::Override(ov_h) => {
            if visited_overrides.insert(ov_h) {
                if let Some(init) = module.overrides[ov_h].init {
                    collect_global_expr_overrides(module, init, visited_exprs, visited_overrides);
                }
            }
        }
        naga::Expression::Constant(c_h) => {
            let init = module.constants[c_h].init;
            collect_global_expr_overrides(module, init, visited_exprs, visited_overrides);
        }
        naga::Expression::Compose { ref components, .. } => {
            for &comp in components {
                collect_global_expr_overrides(module, comp, visited_exprs, visited_overrides);
            }
        }
        naga::Expression::Splat { value, .. } => {
            collect_global_expr_overrides(module, value, visited_exprs, visited_overrides);
        }
        naga::Expression::Swizzle { vector, .. } => {
            collect_global_expr_overrides(module, vector, visited_exprs, visited_overrides);
        }
        naga::Expression::Access { base, index } => {
            collect_global_expr_overrides(module, base, visited_exprs, visited_overrides);
            collect_global_expr_overrides(module, index, visited_exprs, visited_overrides);
        }
        naga::Expression::AccessIndex { base, .. } => {
            collect_global_expr_overrides(module, base, visited_exprs, visited_overrides);
        }
        naga::Expression::Unary { expr, .. } | naga::Expression::As { expr, .. } => {
            collect_global_expr_overrides(module, expr, visited_exprs, visited_overrides);
        }
        naga::Expression::Binary { left, right, .. } => {
            collect_global_expr_overrides(module, left, visited_exprs, visited_overrides);
            collect_global_expr_overrides(module, right, visited_exprs, visited_overrides);
        }
        naga::Expression::Select {
            condition,
            accept,
            reject,
        } => {
            collect_global_expr_overrides(module, condition, visited_exprs, visited_overrides);
            collect_global_expr_overrides(module, accept, visited_exprs, visited_overrides);
            collect_global_expr_overrides(module, reject, visited_exprs, visited_overrides);
        }
        naga::Expression::Relational { argument, .. } => {
            collect_global_expr_overrides(module, argument, visited_exprs, visited_overrides);
        }
        naga::Expression::Math {
            arg,
            arg1,
            arg2,
            arg3,
            ..
        } => {
            collect_global_expr_overrides(module, arg, visited_exprs, visited_overrides);
            if let Some(a1) = arg1 {
                collect_global_expr_overrides(module, a1, visited_exprs, visited_overrides);
            }
            if let Some(a2) = arg2 {
                collect_global_expr_overrides(module, a2, visited_exprs, visited_overrides);
            }
            if let Some(a3) = arg3 {
                collect_global_expr_overrides(module, a3, visited_exprs, visited_overrides);
            }
        }
        _ => {}
    }
}

fn eval_global_int_expr(
    module: &naga::Module,
    expr_h: naga::Handle<naga::Expression>,
) -> Option<i64> {
    match module.global_expressions[expr_h] {
        naga::Expression::Literal(naga::Literal::I32(v)) => Some(v as i64),
        naga::Expression::Literal(naga::Literal::U32(v)) => Some(v as i64),
        naga::Expression::Literal(naga::Literal::AbstractInt(v)) => Some(v),
        naga::Expression::ZeroValue(_) => Some(0),
        naga::Expression::Constant(c_h) => eval_global_int_expr(module, module.constants[c_h].init),
        _ => None,
    }
}

fn validate_power_of_two_int(val: i64) -> Option<u32> {
    if val <= 0 || val > u32::MAX as i64 {
        return None;
    }

    let u = val as u32;
    u.is_power_of_two().then_some(u)
}

pub fn validate_ir(
    module: &naga::Module,
    ctx: &SubgroupSizeContext,
) -> Result<SubgroupSizeMeta, Vec<crate::WgslMessage>> {
    if ctx.entries.is_empty() {
        return Ok(SubgroupSizeMeta::default());
    }

    let mut errors = Vec::new();
    let mut meta = SubgroupSizeMeta::default();

    for entry in &ctx.entries {
        let Some((_, ov)) = module
            .overrides
            .iter()
            .find(|(_, ov)| ov.name.as_deref() == Some(entry.synth_name.as_str()))
        else {
            errors.push(wgsl_error(
                "internal error: synthetic @subgroup_size override missing",
            ));
            continue;
        };

        let is_valid_int_scalar = matches!(
            module.types[ov.ty].inner,
            naga::TypeInner::Scalar(naga::Scalar {
                kind: naga::ScalarKind::Sint | naga::ScalarKind::Uint,
                width: 4,
            }) | naga::TypeInner::Scalar(naga::Scalar {
                kind: naga::ScalarKind::AbstractInt,
                ..
            })
        );
        if !is_valid_int_scalar {
            errors.push(wgsl_error(
                "@subgroup_size argument must resolve to i32 or u32",
            ));
            continue;
        }

        let Some(init_h) = ov.init else {
            errors.push(wgsl_error(
                "@subgroup_size argument must be a const-expression or override-expression",
            ));
            continue;
        };

        let mut visited_exprs = HashSet::new();
        let mut visited_overrides = HashSet::new();
        collect_global_expr_overrides(module, init_h, &mut visited_exprs, &mut visited_overrides);

        let is_override_expr = !visited_overrides.is_empty();
        if is_override_expr {
            let referenced_overrides: Vec<String> = visited_overrides
                .iter()
                .filter_map(|&h| module.overrides[h].name.clone())
                .filter(|name| !ctx.is_synthetic_override(name))
                .collect();

            meta.entries.insert(
                entry.ep_name.clone(),
                EntrySubgroupSize {
                    synth_name: entry.synth_name.clone(),
                    const_value: 0,
                    is_override_expr: true,
                    referenced_overrides,
                },
            );
        } else {
            let Some(val) = eval_global_int_expr(module, init_h) else {
                errors.push(wgsl_error(
                    "@subgroup_size constant expression could not be evaluated",
                ));
                continue;
            };

            let Some(pow2) = validate_power_of_two_int(val) else {
                errors.push(wgsl_error(
                    "@subgroup_size value must be a positive power of two",
                ));
                continue;
            };

            meta.entries.insert(
                entry.ep_name.clone(),
                EntrySubgroupSize {
                    synth_name: entry.synth_name.clone(),
                    const_value: pow2,
                    is_override_expr: false,
                    referenced_overrides: Vec::new(),
                },
            );
        }
    }

    if !errors.is_empty() {
        return Err(errors);
    }

    Ok(meta)
}

pub fn check_required_overrides_present(
    module: &naga::Module,
    meta: &SubgroupSizeMeta,
    target_ep: &str,
    constants: &HashMap<String, f64>,
) -> bool {
    let Some(entry) = meta.entry_for(target_ep) else {
        return true;
    };
    if !entry.is_override_expr {
        return true;
    }

    let Some((_, synth_ov)) = module
        .overrides
        .iter()
        .find(|(_, ov)| ov.name.as_deref() == Some(entry.synth_name.as_str()))
    else {
        return false;
    };
    let Some(init_h) = synth_ov.init else {
        return false;
    };

    let mut visited_exprs = HashSet::new();
    let mut visited_overrides = HashSet::new();
    collect_global_expr_overrides(module, init_h, &mut visited_exprs, &mut visited_overrides);

    for ov_h in visited_overrides {
        let ov = &module.overrides[ov_h];
        if ov.init.is_some() {
            continue;
        }

        let by_id = ov
            .id
            .is_some_and(|id| constants.contains_key(&id.to_string()));
        let by_name = ov
            .name
            .as_ref()
            .is_some_and(|name| constants.contains_key(name));
        if !by_id && !by_name {
            return false;
        }
    }

    true
}

pub fn attach_override_for_bake(
    module: &mut naga::Module,
    meta: &SubgroupSizeMeta,
    target_ep: &str,
) -> bool {
    let Some(entry) = meta.entry_for(target_ep) else {
        return false;
    };
    if !entry.is_override_expr {
        return false;
    }

    let Some((ov_h, _)) = module
        .overrides
        .iter()
        .find(|(_, ov)| ov.name.as_deref() == Some(entry.synth_name.as_str()))
    else {
        return false;
    };

    let Some(ep) = module
        .entry_points
        .iter_mut()
        .find(|ep| ep.stage == naga::ShaderStage::Compute && ep.name == target_ep)
    else {
        return false;
    };

    let expr_h = ep
        .function
        .expressions
        .append(naga::Expression::Override(ov_h), naga::Span::UNDEFINED);
    ep.function
        .named_expressions
        .insert(expr_h, entry.synth_name.clone());
    true
}

pub fn extract_baked_subgroup_size(
    processed_module: &naga::Module,
    meta: &SubgroupSizeMeta,
    target_ep: &str,
) -> Result<u32, ()> {
    let Some(entry) = meta.entry_for(target_ep) else {
        return Ok(0);
    };
    if !entry.is_override_expr {
        return Ok(entry.const_value);
    }

    let Some((_, constant)) = processed_module
        .constants
        .iter()
        .find(|(_, c)| c.name.as_deref() == Some(entry.synth_name.as_str()))
    else {
        return Err(());
    };

    let val = eval_global_int_expr(processed_module, constant.init).ok_or(())?;
    validate_power_of_two_int(val).ok_or(())
}

#[cfg(test)]
mod tests {
    use super::*;
    use crate::{bake_wgsl_with_constants_ex, compile_with_meta};

    #[test]
    fn enable_subgroup_size_control_implies_subgroups() {
        for enable_subgroups in [false, true] {
            let src = format!(
                "{}enable subgroup_size_control;\n\
                 @group(0) @binding(0) var<storage, read_write> out : u32;\n\
                 @compute @workgroup_size(1)\n\
                 fn main(@builtin(subgroup_size) size : u32) {{\n\
                     out = subgroupAdd(size);\n\
                 }}\n",
                if enable_subgroups {
                    "enable subgroups;\n"
                } else {
                    ""
                }
            );
            let res = compile_with_meta(&src).expect("enable subgroup_size_control must compile");
            assert!(res.spirv.is_some());
        }

        let combined = "\
            enable subgroups, subgroup_size_control;\n\
            @compute @workgroup_size(4) @subgroup_size(4)\n\
            fn main() {}\n";
        let res = compile_with_meta(combined).expect("combined enable must compile");
        assert_eq!(res.entry_points[0].required_subgroup_size, 4);
        assert!(res.entry_points[0].has_subgroup_size_attr);

        let reversed = "\
            enable subgroup_size_control, subgroups;\n\
            @compute @workgroup_size(8) @subgroup_size(8)\n\
            fn main() {}\n";
        let res = compile_with_meta(reversed).expect("reversed combined enable must compile");
        assert_eq!(res.entry_points[0].required_subgroup_size, 8);
        assert!(res.entry_points[0].has_subgroup_size_attr);
    }

    #[test]
    fn subgroup_size_requires_extension_enabled() {
        let without_enable = "\
            enable subgroups;\n\
            @compute @workgroup_size(4) @subgroup_size(4)\n\
            fn main() {}\n";
        assert!(compile_with_meta(without_enable).is_err());

        let with_enable = "\
            enable subgroups;\n\
            enable subgroup_size_control;\n\
            @compute @workgroup_size(4) @subgroup_size(4)\n\
            fn main() {}\n";
        let res = compile_with_meta(with_enable).expect("with enable must compile");
        assert_eq!(res.entry_points[0].required_subgroup_size, 4);
        assert!(res.entry_points[0].has_subgroup_size_attr);
        assert!(res.overrides.is_empty(), "synthetic override must not leak");
    }

    #[test]
    fn subgroup_size_only_valid_on_compute_entry_point() {
        let cases = [
            (
                "compute",
                true,
                "enable subgroup_size_control;\n\
                 @compute @workgroup_size(4) @subgroup_size(4)\n\
                 fn main() {}",
            ),
            (
                "compute_reordered",
                true,
                "enable subgroup_size_control;\n\
                 @subgroup_size(4,) @compute @workgroup_size(4)\n\
                 fn main() {}",
            ),
            (
                "vertex",
                false,
                "enable subgroup_size_control;\n\
                 @vertex @subgroup_size(4)\n\
                 fn main() -> @builtin(position) vec4f { return vec4f(0); }",
            ),
            (
                "fragment",
                false,
                "enable subgroup_size_control;\n\
                 @fragment @subgroup_size(4)\n\
                 fn main() -> @location(0) vec4f { return vec4f(0); }",
            ),
            (
                "helper_fn",
                false,
                "enable subgroup_size_control;\n\
                 @subgroup_size(4)\n\
                 fn helper() {}\n\
                 @compute @workgroup_size(4) fn main() { helper(); }",
            ),
            (
                "struct_decl",
                false,
                "enable subgroup_size_control;\n\
                 @subgroup_size(4) struct S { x: u32 }\n\
                 @compute @workgroup_size(4) fn main() {}",
            ),
            (
                "duplicate",
                false,
                "enable subgroup_size_control;\n\
                 @compute @workgroup_size(4) @subgroup_size(4) @subgroup_size(4)\n\
                 fn main() {}",
            ),
            (
                "zero_args",
                false,
                "enable subgroup_size_control;\n\
                 @compute @workgroup_size(4) @subgroup_size()\n\
                 fn main() {}",
            ),
            (
                "two_args",
                false,
                "enable subgroup_size_control;\n\
                 @compute @workgroup_size(4) @subgroup_size(4, 8)\n\
                 fn main() {}",
            ),
        ];

        for (label, should_pass, src) in cases {
            let result = compile_with_meta(src);
            assert_eq!(
                result.is_ok(),
                should_pass,
                "case {label}: expected ok={should_pass}, err={:?}",
                result.as_ref().err()
            );
        }
    }

    #[test]
    fn subgroup_size_value_must_be_const_or_override_i32_or_u32() {
        let cases: &[(&str, &str, &str, bool)] = &[
            ("literal_abstract_int", "4", "", true),
            ("literal_u32", "4u", "", true),
            ("literal_i32", "4i", "", true),
            ("const_i32", "k_i32", "const k_i32: i32 = 4;", true),
            ("const_u32", "k_u32", "const k_u32: u32 = 4;", true),
            ("const_expr_abstract", "2 + 2", "", true),
            ("const_expr_named", "k + 1", "const k = 3;", true),
            ("override_i32", "o_i32", "override o_i32: i32 = 4;", true),
            ("override_u32", "o_u32", "override o_u32: u32 = 4;", true),
            ("override_expr", "o + 1", "override o: u32 = 3;", true),
            ("literal_f32", "4.0f", "", false),
            ("literal_abstract_float", "4.0", "", false),
            ("literal_bool", "true", "", false),
            ("const_f32", "k_f32", "const k_f32: f32 = 4.0;", false),
            ("const_bool", "k_bool", "const k_bool: bool = true;", false),
            ("override_f32", "o_f32", "override o_f32: f32 = 4.0;", false),
            (
                "let_u32",
                "r",
                "fn dummy() -> u32 { let r: u32 = 4; return r; }",
                false,
            ),
            ("var_u32", "v", "var<private> v: u32 = 4;", false),
        ];

        for &(name, expr, decl, pass) in cases {
            let src = format!(
                "enable subgroups;\n\
                 enable subgroup_size_control;\n\
                 {decl}\n\
                 @compute @workgroup_size(4) @subgroup_size({expr})\n\
                 fn main() {{}}\n"
            );
            let res = compile_with_meta(&src);
            assert_eq!(
                res.is_ok(),
                pass,
                "case {name}: expected ok={pass}, err={:?}",
                res.as_ref().err()
            );
            if let Ok(compiled) = res {
                assert!(
                    compiled
                        .overrides
                        .iter()
                        .all(|ov| !ov.name.starts_with(SYNTH_PREFIX)),
                    "case {name}: synthetic override leaked into OverrideInfo"
                );
            }
        }
    }

    #[test]
    fn subgroup_size_constant_must_be_power_of_two() {
        let sizes = [
            0, 1, 2, 3, 4, 5, 8, 9, 15, 16, 32, 33, 48, 64, 65, 100, 128, 256,
        ];
        for size in sizes {
            let src = format!(
                "enable subgroups;\n\
                 enable subgroup_size_control;\n\
                 @compute @workgroup_size({size}) @subgroup_size({size})\n\
                 fn main() {{}}\n"
            );
            let expected = size > 0 && (size as u32).is_power_of_two();
            let res = compile_with_meta(&src);
            assert_eq!(
                res.is_ok(),
                expected,
                "size={size}: expected ok={expected}, err={:?}",
                res.as_ref().err()
            );
            if let Ok(compiled) = res {
                assert_eq!(compiled.entry_points[0].required_subgroup_size, size as u32);
                assert!(compiled.entry_points[0].has_subgroup_size_attr);
            }
        }

        let neg_src = "\
            enable subgroup_size_control;\n\
            @compute @workgroup_size(4) @subgroup_size(-4i)\n\
            fn main() {}\n";
        assert!(compile_with_meta(neg_src).is_err());
    }

    #[test]
    fn subgroup_size_override_baking_and_ep_isolation() {
        let src = "\
            enable subgroups;\n\
            enable subgroup_size_control;\n\
            override S: u32;\n\
            @compute @workgroup_size(S) @subgroup_size(S)\n\
            fn main() {}\n";

        let compiled = compile_with_meta(src).expect("override @subgroup_size must compile");
        assert_eq!(compiled.entry_points[0].required_subgroup_size, 0);
        assert!(compiled.entry_points[0].has_subgroup_size_attr);
        assert_eq!(compiled.overrides.len(), 1);
        assert_eq!(compiled.overrides[0].name, "S");
        assert!(compiled.overrides[0].statically_used);
        assert_eq!(compiled.overrides[0].statically_used_by, vec!["main"]);

        // Missing required override fails bake.
        assert!(bake_wgsl_with_constants_ex(src, HashMap::new(), Some("main")).is_none());

        // Non-power-of-two override values fail bake.
        for bad in [0, 3, 5, 7, 15, 31, 63, 127] {
            let mut kvs = HashMap::new();
            kvs.insert("S".to_string(), bad as f64);
            assert!(
                bake_wgsl_with_constants_ex(src, kvs, Some("main")).is_none(),
                "bad override S={bad} must fail bake"
            );
        }

        // Valid power-of-two override values succeed and report baked required_subgroup_size.
        for good in [4u32, 8, 16, 32, 64] {
            let mut kvs = HashMap::new();
            kvs.insert("S".to_string(), good as f64);
            let baked = bake_wgsl_with_constants_ex(src, kvs, Some("main"))
                .expect("valid power-of-two override must bake");
            assert!(!baked.spirv.is_empty());
            assert_eq!(baked.required_subgroup_size, good);
        }

        // Unselected entry point with invalid override default must NOT fail selected EP.
        let multi_ep = "\
            enable subgroup_size_control;\n\
            override bad_s: u32 = 3u;\n\
            override good_s: u32 = 16u;\n\
            @compute @workgroup_size(4) @subgroup_size(bad_s)\n\
            fn ep_bad() {}\n\
            @compute @workgroup_size(16) @subgroup_size(good_s)\n\
            fn ep_good() {}\n\
            @compute @workgroup_size(4)\n\
            fn ep_plain() {}\n";

        let compiled_multi = compile_with_meta(multi_ep).expect("multi-EP shader must compile");
        assert_eq!(compiled_multi.overrides.len(), 2);

        let baked_good = bake_wgsl_with_constants_ex(multi_ep, HashMap::new(), Some("ep_good"))
            .expect("ep_good must bake despite bad_s on ep_bad");
        assert_eq!(baked_good.required_subgroup_size, 16);

        let baked_plain = bake_wgsl_with_constants_ex(multi_ep, HashMap::new(), Some("ep_plain"))
            .expect("ep_plain must bake despite bad_s on ep_bad");
        assert_eq!(baked_plain.required_subgroup_size, 0);

        assert!(bake_wgsl_with_constants_ex(multi_ep, HashMap::new(), Some("ep_bad")).is_none());

        // @id override + UTF-8 comments + misplaced enable rejection.
        let id_src = "\
            // Ελληνικά σχόλια 🚀\n\
            enable subgroup_size_control;\n\
            @id(7) override S: u32;\n\
            @compute @workgroup_size(S) @subgroup_size(S)\n\
            fn main() {}\n";
        let compiled_id = compile_with_meta(id_src).expect("@id override shader must compile");
        assert_eq!(compiled_id.overrides.len(), 1);
        assert_eq!(compiled_id.overrides[0].identifier, "7");
        assert_eq!(compiled_id.overrides[0].statically_used_by, vec!["main"]);

        let mut id_kvs = HashMap::new();
        id_kvs.insert("7".to_string(), 32.0);
        let baked_id = bake_wgsl_with_constants_ex(id_src, id_kvs, Some("main"))
            .expect("@id override must bake");
        assert_eq!(baked_id.required_subgroup_size, 32);

        let misplaced_enable = "\
            @compute @workgroup_size(4) @subgroup_size(4)\n\
            fn main() {}\n\
            enable subgroup_size_control;\n";
        assert!(compile_with_meta(misplaced_enable).is_err());
    }

    #[test]
    fn user_override_with_synth_prefix_is_preserved_in_reflection() {
        // Without @subgroup_size: user override `_pe_ssc_count` must appear in reflection.
        let without_ssc = "\
            override _pe_ssc_count: u32 = 1u;\n\
            @compute @workgroup_size(1)\n\
            fn main() { _ = _pe_ssc_count; }\n";
        let compiled_without = compile_with_meta(without_ssc)
            .expect("shader with _pe_ssc_count override without @subgroup_size must compile");
        assert_eq!(compiled_without.overrides.len(), 1);
        assert_eq!(compiled_without.overrides[0].name, "_pe_ssc_count");

        // With @subgroup_size(32): `_pe_ssc_count` must appear while synthetic override stays hidden.
        let with_ssc = "\
            enable subgroup_size_control;\n\
            override _pe_ssc_count: u32 = 1u;\n\
            @compute @workgroup_size(32) @subgroup_size(32)\n\
            fn main() { _ = _pe_ssc_count; }\n";
        let compiled_with = compile_with_meta(with_ssc)
            .expect("shader with _pe_ssc_count override and @subgroup_size must compile");
        assert_eq!(compiled_with.overrides.len(), 1);
        assert_eq!(compiled_with.overrides[0].name, "_pe_ssc_count");
        assert_eq!(compiled_with.entry_points[0].required_subgroup_size, 32);
        assert!(compiled_with.entry_points[0].has_subgroup_size_attr);

        // Exact collision with default synthetic name `_pe_ssc_0` must disambiguate cleanly.
        let exact_collision = "\
            enable subgroup_size_control;\n\
            override _pe_ssc_0: u32 = 16u;\n\
            @compute @workgroup_size(32) @subgroup_size(_pe_ssc_0)\n\
            fn main() { _ = _pe_ssc_0; }\n";
        let compiled_collision = compile_with_meta(exact_collision)
            .expect("shader with user override _pe_ssc_0 must disambiguate synthetic override");
        assert_eq!(compiled_collision.overrides.len(), 1);
        assert_eq!(compiled_collision.overrides[0].name, "_pe_ssc_0");
        assert_eq!(
            compiled_collision.overrides[0].statically_used_by,
            vec!["main"]
        );

        let baked = bake_wgsl_with_constants_ex(exact_collision, HashMap::new(), Some("main"))
            .expect("shader with user override _pe_ssc_0 must bake");
        assert_eq!(baked.required_subgroup_size, 16);
    }

    #[test]
    fn subgroup_size_unicode_entry_points_and_template_commas() {
        let pi_src = "\
            enable subgroup_size_control;\n\
            @compute @workgroup_size(32) @subgroup_size(32)\n\
            fn π() {}\n";
        let compiled_pi = compile_with_meta(pi_src)
            .expect("Unicode entry point fn π with @subgroup_size must compile");
        assert_eq!(compiled_pi.entry_points.len(), 1);
        assert_eq!(compiled_pi.entry_points[0].name, "π");
        assert_eq!(compiled_pi.entry_points[0].required_subgroup_size, 32);
        assert!(compiled_pi.entry_points[0].has_subgroup_size_attr);

        let alpha_src = "\
            enable subgroup_size_control;\n\
            @compute @workgroup_size(16) @subgroup_size(16)\n\
            fn α_main() {}\n";
        let compiled_alpha = compile_with_meta(alpha_src)
            .expect("Unicode entry point fn α_main with @subgroup_size must compile");
        assert_eq!(compiled_alpha.entry_points[0].name, "α_main");
        assert_eq!(compiled_alpha.entry_points[0].required_subgroup_size, 16);
        assert!(compiled_alpha.entry_points[0].has_subgroup_size_attr);

        let template_arg_src = "\
            enable subgroup_size_control;\n\
            @compute @workgroup_size(32) @subgroup_size(array<u32, 1>(32u)[0])\n\
            fn main() {}\n";
        let compiled_tmpl = compile_with_meta(template_arg_src)
            .expect("@subgroup_size with array<u32, 1> template comma must compile");
        assert_eq!(compiled_tmpl.entry_points[0].required_subgroup_size, 32);
        assert!(compiled_tmpl.entry_points[0].has_subgroup_size_attr);

        let template_trailing_comma = "\
            enable subgroup_size_control;\n\
            @compute @workgroup_size(32) @subgroup_size(array<u32, 1>(32u)[0],)\n\
            fn main() {}\n";
        let compiled_trailing = compile_with_meta(template_trailing_comma)
            .expect("@subgroup_size with template comma and trailing comma must compile");
        assert_eq!(compiled_trailing.entry_points[0].required_subgroup_size, 32);

        let template_two_args = "\
            enable subgroup_size_control;\n\
            @compute @workgroup_size(32) @subgroup_size(array<u32, 1>(32u)[0], 8)\n\
            fn main() {}\n";
        assert!(compile_with_meta(template_two_args).is_err());

        let comparison_two_args = "\
            enable subgroup_size_control;\n\
            @compute @workgroup_size(32) @subgroup_size(1 < 2, 3 > 4)\n\
            fn main() {}\n";
        assert!(compile_with_meta(comparison_two_args).is_err());
    }

    #[test]
    fn malformed_enable_directives_are_rejected() {
        let malformed_cases = [
            (
                "leading_comma",
                "enable ,subgroup_size_control;\n\
                 @compute @workgroup_size(32) @subgroup_size(32)\n\
                 fn main() {}\n",
            ),
            (
                "leading_comma_no_attr",
                "enable ,subgroup_size_control;\n\
                 @compute @workgroup_size(32)\n\
                 fn main() {}\n",
            ),
            (
                "double_comma",
                "enable subgroups,, subgroup_size_control;\n\
                 @compute @workgroup_size(32) @subgroup_size(32)\n\
                 fn main() {}\n",
            ),
            (
                "missing_comma",
                "enable subgroups subgroup_size_control;\n\
                 @compute @workgroup_size(32) @subgroup_size(32)\n\
                 fn main() {}\n",
            ),
            (
                "double_trailing_comma",
                "enable subgroups, subgroup_size_control,,;\n\
                 @compute @workgroup_size(32) @subgroup_size(32)\n\
                 fn main() {}\n",
            ),
        ];

        for (label, src) in malformed_cases {
            assert!(
                compile_with_meta(src).is_err(),
                "malformed enable case `{label}` must fail compilation"
            );
        }

        let valid_trailing = "\
            enable subgroups, subgroup_size_control,;\n\
            @compute @workgroup_size(32) @subgroup_size(32)\n\
            fn main() {}\n";
        let compiled_trailing = compile_with_meta(valid_trailing)
            .expect("enable with valid trailing comma must compile");
        assert_eq!(compiled_trailing.entry_points[0].required_subgroup_size, 32);
        assert!(compiled_trailing.entry_points[0].has_subgroup_size_attr);

        let valid_single_trailing = "\
            enable subgroup_size_control,;\n\
            @compute @workgroup_size(16) @subgroup_size(16)\n\
            fn main() {}\n";
        let compiled_single = compile_with_meta(valid_single_trailing)
            .expect("single enable with valid trailing comma must compile");
        assert_eq!(compiled_single.entry_points[0].required_subgroup_size, 16);
        assert!(compiled_single.entry_points[0].has_subgroup_size_attr);
    }

    #[test]
    fn wgsl_blankspace_and_line_break_forms_compile() {
        let cases: &[(&str, &str, u32)] = &[
            (
                "form_feed_enable",
                "enable\x0Csubgroup_size_control;\n\
                 @compute @workgroup_size(4) @subgroup_size(4)\n\
                 fn main() {}\n",
                4,
            ),
            (
                "cr_comment_before_enable",
                "// comment\renable subgroup_size_control;\n\
                 @compute @workgroup_size(8) @subgroup_size(8)\n\
                 fn main() {}\n",
                8,
            ),
            (
                "nel_enable",
                "enable\u{0085}subgroup_size_control;\n\
                 @compute @workgroup_size(4) @subgroup_size(4)\n\
                 fn main() {}\n",
                4,
            ),
            (
                "lrm_enable",
                "enable\u{200E}subgroup_size_control;\n\
                 @compute @workgroup_size(8) @subgroup_size(8)\n\
                 fn main() {}\n",
                8,
            ),
            (
                "lrm_after_comma_in_enable_list",
                "enable subgroups,\u{200E}subgroup_size_control;\n\
                 @compute @workgroup_size(16) @subgroup_size(16)\n\
                 fn main() {}\n",
                16,
            ),
            (
                "line_separator_comment_before_enable",
                "// comment\u{2028}enable subgroup_size_control;\n\
                 @compute @workgroup_size(32) @subgroup_size(32)\n\
                 fn main() {}\n",
                32,
            ),
            (
                "unicode_blankspace_in_attribute_chain",
                "enable subgroup_size_control;\n\
                 @compute\u{200E}@workgroup_size(16)\u{0085}\
                 @subgroup_size(\u{200E}16\u{200F})\x0Cfn main() {}\n",
                16,
            ),
        ];

        for &(label, src, expected_size) in cases {
            let compiled = compile_with_meta(src)
                .unwrap_or_else(|errs| panic!("case `{label}` must compile, got: {errs:?}"));

            assert_eq!(
                compiled.entry_points[0].required_subgroup_size,
                expected_size,
                "case `{label}` required_subgroup_size mismatch"
            );
            assert!(
                compiled.entry_points[0].has_subgroup_size_attr,
                "case `{label}` must set has_subgroup_size_attr"
            );
        }
    }

    #[test]
    fn commented_out_enable_directives_are_rejected() {
        let cases = [
            (
                "line_comment",
                "// enable subgroup_size_control;\n\
                 @compute @workgroup_size(4) @subgroup_size(4)\n\
                 fn main() {}\n",
            ),
            (
                "nested_block_comment",
                "/* outer /* enable subgroup_size_control; */ */\n\
                 @compute @workgroup_size(4) @subgroup_size(4)\n\
                 fn main() {}\n",
            ),
        ];

        for (label, src) in cases {
            assert!(
                compile_with_meta(src).is_err(),
                "commented-out enable case `{label}` must be rejected"
            );
        }
    }

    #[test]
    fn unicode_xid_continue_entry_point_name_preserves_subgroup_size() {
        let ep_name = "e\u{0301}";
        let src = "\
            enable subgroup_size_control;\n\
            @compute @workgroup_size(16) @subgroup_size(16)\n\
            fn e\u{0301}() {}\n";

        let (preprocessed, ctx) =
            preprocess_source(src).expect("unicode entry point must preprocess");
        assert_eq!(ctx.entries.len(), 1);
        assert_eq!(ctx.entries[0].ep_name, ep_name);

        let module =
            naga::front::wgsl::parse_str(&preprocessed).expect("preprocessed WGSL must parse");
        let meta = validate_ir(&module, &ctx).expect("subgroup size IR validation must succeed");
        let entry = meta
            .entry_for(ep_name)
            .expect("SubgroupSizeMeta must preserve full XID_Continue entry point name");
        assert_eq!(entry.const_value, 16);
        assert!(!entry.is_override_expr);

        let compiled =
            compile_with_meta(src).expect("unicode entry point with @subgroup_size must compile");
        assert_eq!(compiled.entry_points.len(), 1);
        assert_eq!(compiled.entry_points[0].name, ep_name);
        assert_eq!(compiled.entry_points[0].required_subgroup_size, 16);
        assert!(compiled.entry_points[0].has_subgroup_size_attr);
    }
}
