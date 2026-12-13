use std::collections::{HashMap, HashSet, VecDeque};

use naga::valid::Capabilities;

const EXTENSION_NAME: &str = "atomic_vec2u_min_max";
const MARKER_STRUCT_NAME: &str = "_pe_atomic_vec2u";
const MIN_HELPER_NAME: &str = "_pe_atomic_store_min_vec2u";
const MAX_HELPER_NAME: &str = "_pe_atomic_store_max_vec2u";
const MIN_HELPER_PP_PREFIX: &str = "_pe_atomic_store_min_vec2u_pp";
const MAX_HELPER_PP_PREFIX: &str = "_pe_atomic_store_max_vec2u_pp";

#[derive(Clone, Debug, Default)]
pub struct AtomicVec2uContext {
    #[cfg_attr(not(test), allow(dead_code))]
    pub has_enable: bool,
    pub uses_atomic_vec2u: bool,
}

pub fn extra_capabilities(ctx: &AtomicVec2uContext) -> Capabilities {
    if ctx.uses_atomic_vec2u {
        Capabilities::SHADER_INT64 | Capabilities::SHADER_INT64_ATOMIC_MIN_MAX
    } else {
        Capabilities::empty()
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

fn is_ident_char(c: u8) -> bool {
    c.is_ascii_alphanumeric() || c == b'_'
}

fn is_ident_start(c: u8) -> bool {
    c.is_ascii_alphabetic() || c == b'_'
}

fn mask_comments_preserve_len(source: &str) -> String {
    let bytes = source.as_bytes();
    let mut out = bytes.to_vec();
    let mut i = 0usize;

    while i < bytes.len() {
        if i + 1 < bytes.len() && bytes[i] == b'/' && bytes[i + 1] == b'/' {
            out[i] = b' ';
            out[i + 1] = b' ';
            i += 2;
            while i < bytes.len() && bytes[i] != b'\n' {
                if bytes[i] != b'\r' {
                    out[i] = b' ';
                }
                i += 1;
            }
            continue;
        }

        if i + 1 < bytes.len() && bytes[i] == b'/' && bytes[i + 1] == b'*' {
            out[i] = b' ';
            out[i + 1] = b' ';
            i += 2;
            let mut depth = 1i32;
            while i < bytes.len() && depth > 0 {
                if i + 1 < bytes.len() && bytes[i] == b'/' && bytes[i + 1] == b'*' {
                    out[i] = b' ';
                    out[i + 1] = b' ';
                    depth += 1;
                    i += 2;
                    continue;
                }
                if i + 1 < bytes.len() && bytes[i] == b'*' && bytes[i + 1] == b'/' {
                    out[i] = b' ';
                    out[i + 1] = b' ';
                    depth -= 1;
                    i += 2;
                    continue;
                }
                if bytes[i] != b'\n' && bytes[i] != b'\r' {
                    out[i] = b' ';
                }
                i += 1;
            }
            continue;
        }

        i += 1;
    }

    String::from_utf8(out).unwrap_or_else(|_| source.to_string())
}

fn blank_preserving_newlines(bytes: &mut [u8], start: usize, end: usize) {
    let end = end.min(bytes.len());
    for b in &mut bytes[start..end] {
        if *b != b'\n' && *b != b'\r' {
            *b = b' ';
        }
    }
}

fn skip_ws(bytes: &[u8], mut pos: usize) -> usize {
    while pos < bytes.len() && bytes[pos].is_ascii_whitespace() {
        pos += 1;
    }
    pos
}

fn read_ident(scan: &str, pos: usize) -> Option<(&str, usize)> {
    let bytes = scan.as_bytes();
    if pos >= bytes.len() || !is_ident_start(bytes[pos]) {
        return None;
    }
    let mut end = pos + 1;
    while end < bytes.len() && is_ident_char(bytes[end]) {
        end += 1;
    }
    Some((&scan[pos..end], end))
}

fn find_matching_angle(scan: &str, open: usize) -> Option<usize> {
    let bytes = scan.as_bytes();
    if bytes.get(open) != Some(&b'<') {
        return None;
    }
    let mut depth = 0i32;
    let mut i = open;
    while i < bytes.len() {
        match bytes[i] {
            b'<' => depth += 1,
            b'>' => {
                depth -= 1;
                if depth == 0 {
                    return Some(i);
                }
            }
            b';' | b'{' | b'}' => return None,
            _ => {}
        }
        i += 1;
    }
    None
}

fn find_matching_paren(scan: &str, open: usize) -> Option<usize> {
    let bytes = scan.as_bytes();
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

fn find_keyword_from(scan: &str, keyword: &str, mut pos: usize) -> Option<usize> {
    let bytes = scan.as_bytes();
    while let Some(rel) = scan[pos..].find(keyword) {
        let start = pos + rel;
        let end = start + keyword.len();
        let before_ok = start == 0 || !is_ident_char(bytes[start - 1]);
        let after_ok = end == bytes.len() || !is_ident_char(bytes[end]);
        if before_ok && after_ok {
            return Some(start);
        }
        pos = start + 1;
    }
    None
}

// Strips `atomic_vec2u_min_max` from `enable` directives in the module directive prologue.
// Leaves directives after module declarations intact so Naga rejects misplaced enables.
fn strip_enable_in_prologue(source: &str, scan: &str) -> (String, bool) {
    let bytes = scan.as_bytes();
    let mut out = source.as_bytes().to_vec();
    let mut pos = skip_ws(bytes, 0);
    let mut has_enable = false;

    while pos < bytes.len() {
        let Some((kw, kw_end)) = read_ident(scan, pos) else {
            break;
        };

        if kw == "diagnostic" {
            let open = skip_ws(bytes, kw_end);
            let Some(close) = find_matching_paren(scan, open) else {
                break;
            };
            let semi = skip_ws(bytes, close + 1);
            if bytes.get(semi) != Some(&b';') {
                break;
            }
            pos = skip_ws(bytes, semi + 1);
            continue;
        }

        if kw != "enable" && kw != "requires" {
            break;
        }

        let Some(rel_semi) = scan[kw_end..].find(';') else {
            break;
        };
        let semi = kw_end + rel_semi;
        let list = &bytes[kw_end..semi];
        let is_valid_list = list
            .iter()
            .all(|&c| is_ident_char(c) || c == b',' || c.is_ascii_whitespace());
        if !is_valid_list {
            break;
        }

        if kw == "enable" {
            let mut idents: Vec<(usize, usize)> = Vec::new();
            let mut p = kw_end;
            while p < semi {
                if !is_ident_char(bytes[p]) {
                    p += 1;
                    continue;
                }
                let start = p;
                while p < semi && is_ident_char(bytes[p]) {
                    p += 1;
                }
                idents.push((start, p));
            }

            let matches: Vec<usize> = idents
                .iter()
                .enumerate()
                .filter_map(|(idx, &(s, e))| (&scan[s..e] == EXTENSION_NAME).then_some(idx))
                .collect();

            if !matches.is_empty() {
                has_enable = true;
                if matches.len() == idents.len() {
                    blank_preserving_newlines(&mut out, pos, semi + 1);
                } else {
                    for &idx in &matches {
                        let (start, end) = idents[idx];
                        let comma_after = skip_ws(bytes, end);
                        if comma_after < semi && bytes[comma_after] == b',' {
                            blank_preserving_newlines(&mut out, start, comma_after + 1);
                        } else {
                            let mut comma_before = start;
                            while comma_before > kw_end
                                && bytes[comma_before - 1].is_ascii_whitespace()
                            {
                                comma_before -= 1;
                            }
                            if comma_before > kw_end && bytes[comma_before - 1] == b',' {
                                blank_preserving_newlines(&mut out, comma_before - 1, end);
                            } else {
                                blank_preserving_newlines(&mut out, start, end);
                            }
                        }
                    }
                }
            }
        }

        pos = skip_ws(bytes, semi + 1);
    }

    let stripped = String::from_utf8(out).unwrap_or_else(|_| source.to_string());
    (stripped, has_enable)
}

fn compact_ws(s: &str) -> String {
    s.chars().filter(|c| !c.is_whitespace()).collect()
}

fn collect_type_aliases(scan: &str) -> HashMap<String, String> {
    let mut aliases = HashMap::new();
    let bytes = scan.as_bytes();
    let mut depth = 0i32;
    let mut pos = 0usize;

    while pos < bytes.len() {
        match bytes[pos] {
            b'{' => {
                depth += 1;
                pos += 1;
                continue;
            }
            b'}' => {
                depth -= 1;
                pos += 1;
                continue;
            }
            _ => {}
        }

        if depth == 0 && bytes[pos] == b'a' {
            if let Some((kw, kw_end)) = read_ident(scan, pos) {
                if kw == "alias" && (pos == 0 || !is_ident_char(bytes[pos - 1])) {
                    let name_pos = skip_ws(bytes, kw_end);
                    if let Some((name, name_end)) = read_ident(scan, name_pos) {
                        let eq_pos = skip_ws(bytes, name_end);
                        if bytes.get(eq_pos) == Some(&b'=') {
                            if let Some(rel_semi) = scan[eq_pos + 1..].find(';') {
                                let target = compact_ws(&scan[eq_pos + 1..eq_pos + 1 + rel_semi]);
                                aliases.insert(name.to_string(), target);
                                pos = eq_pos + 1 + rel_semi + 1;
                                continue;
                            }
                        }
                    }
                }
            }
        }

        pos += 1;
    }

    aliases
}

fn strip_trailing_comma(s: &str) -> &str {
    s.strip_suffix(',').unwrap_or(s)
}

fn resolves_to_u32(ty: &str, aliases: &HashMap<String, String>, depth: usize) -> bool {
    if depth > 16 {
        return false;
    }
    let clean = strip_trailing_comma(ty);
    if clean == "u32" {
        return true;
    }
    aliases
        .get(clean)
        .is_some_and(|next| resolves_to_u32(next, aliases, depth + 1))
}

fn resolves_to_vec2u(ty: &str, aliases: &HashMap<String, String>, depth: usize) -> bool {
    if depth > 16 {
        return false;
    }
    let clean = strip_trailing_comma(ty);
    if clean == "vec2u" {
        return true;
    }
    if let Some(inner) = clean.strip_prefix("vec2<").and_then(|s| s.strip_suffix('>')) {
        return resolves_to_u32(inner, aliases, depth + 1);
    }
    aliases
        .get(clean)
        .is_some_and(|next| resolves_to_vec2u(next, aliases, depth + 1))
}

fn prev_non_ws_token(scan: &str, pos: usize) -> (Option<u8>, Option<&str>) {
    let bytes = scan.as_bytes();
    let mut end = pos;
    while end > 0 && bytes[end - 1].is_ascii_whitespace() {
        end -= 1;
    }
    if end == 0 {
        return (None, None);
    }
    let last_ch = bytes[end - 1];
    if !is_ident_char(last_ch) {
        return (Some(last_ch), None);
    }
    let mut start = end;
    while start > 0 && is_ident_char(bytes[start - 1]) {
        start -= 1;
    }
    (Some(last_ch), Some(&scan[start..end]))
}

fn validate_workgroup_atomic_vec2u_early(rewritten: &str) -> Vec<crate::WgslMessage> {
    let Ok(module) = naga::front::wgsl::parse_str(rewritten) else {
        return Vec::new();
    };
    let Some(marker_ty) = module
        .types
        .iter()
        .find_map(|(h, ty)| (ty.name.as_deref() == Some(MARKER_STRUCT_NAME)).then_some(h))
    else {
        return Vec::new();
    };

    for (_, gv) in module.global_variables.iter() {
        if gv.space == naga::AddressSpace::WorkGroup
            && type_contains_handle(&module, gv.ty, marker_ty, &mut HashSet::new())
        {
            return vec![wgsl_error(
                "atomic<vec2<u32>> is not allowed in workgroup address space",
            )];
        }
    }

    for (_, ty) in module.types.iter() {
        if let naga::TypeInner::Pointer {
            base,
            space: naga::AddressSpace::WorkGroup,
        } = ty.inner
        {
            if type_contains_handle(&module, base, marker_ty, &mut HashSet::new()) {
                return vec![wgsl_error(
                    "atomic<vec2<u32>> is not allowed in workgroup address space",
                )];
            }
        }
    }

    Vec::new()
}

pub fn preprocess_source(
    source: &str,
) -> Result<(String, AtomicVec2uContext), Vec<crate::WgslMessage>> {
    if !source.contains(EXTENSION_NAME)
        && !source.contains("atomicStoreMin")
        && !source.contains("atomicStoreMax")
    {
        return Ok((source.to_string(), AtomicVec2uContext::default()));
    }

    let scan = mask_comments_preserve_len(source);
    let (stripped, has_enable) = strip_enable_in_prologue(source, &scan);
    if !has_enable {
        return Ok((source.to_string(), AtomicVec2uContext::default()));
    }

    let stripped_scan = mask_comments_preserve_len(&stripped);
    let bytes = stripped_scan.as_bytes();
    let aliases = collect_type_aliases(&stripped_scan);

    let mut edits: Vec<(usize, usize, &'static str)> = Vec::new();
    let mut uses_atomic_type = false;
    let mut uses_min = false;
    let mut uses_max = false;

    // Rewrite `atomic<vec2u>` / `atomic<vec2<u32>>` (including trailing commas and aliases).
    let mut pos = 0usize;
    while let Some(start) = find_keyword_from(&stripped_scan, "atomic", pos) {
        pos = start + "atomic".len();
        let open = skip_ws(bytes, pos);
        if bytes.get(open) != Some(&b'<') {
            continue;
        }
        let Some(close) = find_matching_angle(&stripped_scan, open) else {
            continue;
        };
        let arg = compact_ws(&stripped_scan[open + 1..close]);
        if resolves_to_vec2u(&arg, &aliases, 0) {
            edits.push((start, close + 1, MARKER_STRUCT_NAME));
            uses_atomic_type = true;
            pos = close + 1;
        }
    }

    // Rewrite `atomicStoreMin(...)` and `atomicStoreMax(...)` calls.
    for (builtin, helper, flag) in [
        ("atomicStoreMin", MIN_HELPER_NAME, &mut uses_min),
        ("atomicStoreMax", MAX_HELPER_NAME, &mut uses_max),
    ] {
        let mut call_pos = 0usize;
        while let Some(start) = find_keyword_from(&stripped_scan, builtin, call_pos) {
            call_pos = start + builtin.len();
            let (prev_ch, prev_kw) = prev_non_ws_token(&stripped_scan, start);
            if prev_ch == Some(b'.') || prev_kw == Some("fn") {
                continue;
            }
            let open = skip_ws(bytes, call_pos);
            if bytes.get(open) != Some(&b'(') {
                continue;
            }
            edits.push((start, call_pos, helper));
            *flag = true;
        }
    }

    let uses_atomic_vec2u = uses_atomic_type || uses_min || uses_max;
    if !uses_atomic_vec2u {
        return Ok((
            stripped,
            AtomicVec2uContext {
                has_enable: true,
                uses_atomic_vec2u: false,
            },
        ));
    }

    edits.sort_by_key(|&(start, _, _)| start);
    let mut rewritten = String::with_capacity(stripped.len() + 256);
    let mut cursor = 0usize;
    for (start, end, replacement) in edits {
        if start < cursor {
            continue;
        }
        rewritten.push_str(&stripped[cursor..start]);
        rewritten.push_str(replacement);
        cursor = end;
    }
    rewritten.push_str(&stripped[cursor..]);

    // Append synthetic declarations at the end so user line/column numbers stay unchanged.
    rewritten.push_str(
        "\nstruct _pe_atomic_vec2u {\n    @align(8) lo: atomic<u32>,\n    hi: atomic<u32>,\n}\n",
    );
    if uses_min {
        rewritten.push_str(
            "fn _pe_atomic_store_min_vec2u(_p: ptr<storage, _pe_atomic_vec2u, read_write>, _v: vec2<u32>) {\n    _ = atomicMin(&(*_p).lo, _v.x);\n    _ = atomicMin(&(*_p).hi, _v.y);\n}\n",
        );
    }
    if uses_max {
        rewritten.push_str(
            "fn _pe_atomic_store_max_vec2u(_p: ptr<storage, _pe_atomic_vec2u, read_write>, _v: vec2<u32>) {\n    _ = atomicMax(&(*_p).lo, _v.x);\n    _ = atomicMax(&(*_p).hi, _v.y);\n}\n",
        );
    }

    // Catch workgroup uses (including uncalled `ptr<workgroup, S>` parameters that
    // `lower_pointer_parameters_source` would blank out before `lower_ir`).
    if stripped_scan.contains("workgroup") {
        let early_errors = validate_workgroup_atomic_vec2u_early(&rewritten);
        if !early_errors.is_empty() {
            return Err(early_errors);
        }
    }

    Ok((
        rewritten,
        AtomicVec2uContext {
            has_enable: true,
            uses_atomic_vec2u: true,
        },
    ))
}

fn type_contains_handle(
    module: &naga::Module,
    ty: naga::Handle<naga::Type>,
    target: naga::Handle<naga::Type>,
    visited: &mut HashSet<naga::Handle<naga::Type>>,
) -> bool {
    if ty == target {
        return true;
    }
    if !visited.insert(ty) {
        return false;
    }

    match &module.types[ty].inner {
        naga::TypeInner::Array { base, .. }
        | naga::TypeInner::Pointer { base, .. }
        | naga::TypeInner::BindingArray { base, .. } => {
            type_contains_handle(module, *base, target, visited)
        }
        naga::TypeInner::Struct { members, .. } => members
            .iter()
            .any(|m| type_contains_handle(module, m.ty, target, visited)),
        _ => false,
    }
}

fn is_rw_storage(space: naga::AddressSpace) -> bool {
    matches!(
        space,
        naga::AddressSpace::Storage { access } if access.contains(naga::StorageAccess::STORE)
    )
}

fn collect_called_functions(block: &naga::Block, out: &mut Vec<naga::Handle<naga::Function>>) {
    for stmt in block.iter() {
        match stmt {
            naga::Statement::Call { function, .. } => out.push(*function),
            naga::Statement::Block(inner) => collect_called_functions(inner, out),
            naga::Statement::If { accept, reject, .. } => {
                collect_called_functions(accept, out);
                collect_called_functions(reject, out);
            }
            naga::Statement::Switch { cases, .. } => {
                for case in cases {
                    collect_called_functions(&case.body, out);
                }
            }
            naga::Statement::Loop {
                body, continuing, ..
            } => {
                collect_called_functions(body, out);
                collect_called_functions(continuing, out);
            }
            _ => {}
        }
    }
}

fn find_first_atomic_pointer(block: &naga::Block) -> Option<naga::Handle<naga::Expression>> {
    for stmt in block.iter() {
        match stmt {
            naga::Statement::Atomic { pointer, .. } => return Some(*pointer),
            naga::Statement::Block(inner) => {
                if let Some(p) = find_first_atomic_pointer(inner) {
                    return Some(p);
                }
            }
            naga::Statement::If { accept, reject, .. } => {
                if let Some(p) = find_first_atomic_pointer(accept)
                    .or_else(|| find_first_atomic_pointer(reject))
                {
                    return Some(p);
                }
            }
            naga::Statement::Switch { cases, .. } => {
                for case in cases {
                    if let Some(p) = find_first_atomic_pointer(&case.body) {
                        return Some(p);
                    }
                }
            }
            naga::Statement::Loop {
                body, continuing, ..
            } => {
                if let Some(p) = find_first_atomic_pointer(body)
                    .or_else(|| find_first_atomic_pointer(continuing))
                {
                    return Some(p);
                }
            }
            _ => {}
        }
    }
    None
}

fn clone_expr_dag(
    src: &naga::Arena<naga::Expression>,
    handle: naga::Handle<naga::Expression>,
    dst: &mut naga::Arena<naga::Expression>,
    body: &mut naga::Block,
    remap: &mut HashMap<naga::Handle<naga::Expression>, naga::Handle<naga::Expression>>,
) -> naga::Handle<naga::Expression> {
    if let Some(&mapped) = remap.get(&handle) {
        return mapped;
    }

    let span = src.get_span(handle);
    let cloned = match src[handle].clone() {
        naga::Expression::Access { base, index } => naga::Expression::Access {
            base: clone_expr_dag(src, base, dst, body, remap),
            index: clone_expr_dag(src, index, dst, body, remap),
        },
        naga::Expression::AccessIndex { base, index } => naga::Expression::AccessIndex {
            base: clone_expr_dag(src, base, dst, body, remap),
            index,
        },
        naga::Expression::Splat { size, value } => naga::Expression::Splat {
            size,
            value: clone_expr_dag(src, value, dst, body, remap),
        },
        naga::Expression::Swizzle {
            size,
            vector,
            pattern,
        } => naga::Expression::Swizzle {
            size,
            vector: clone_expr_dag(src, vector, dst, body, remap),
            pattern,
        },
        naga::Expression::Compose { ty, components } => naga::Expression::Compose {
            ty,
            components: components
                .into_iter()
                .map(|c| clone_expr_dag(src, c, dst, body, remap))
                .collect(),
        },
        naga::Expression::Load { pointer } => naga::Expression::Load {
            pointer: clone_expr_dag(src, pointer, dst, body, remap),
        },
        naga::Expression::Unary { op, expr } => naga::Expression::Unary {
            op,
            expr: clone_expr_dag(src, expr, dst, body, remap),
        },
        naga::Expression::Binary { op, left, right } => naga::Expression::Binary {
            op,
            left: clone_expr_dag(src, left, dst, body, remap),
            right: clone_expr_dag(src, right, dst, body, remap),
        },
        naga::Expression::Select {
            condition,
            accept,
            reject,
        } => naga::Expression::Select {
            condition: clone_expr_dag(src, condition, dst, body, remap),
            accept: clone_expr_dag(src, accept, dst, body, remap),
            reject: clone_expr_dag(src, reject, dst, body, remap),
        },
        naga::Expression::As {
            expr,
            kind,
            convert,
        } => naga::Expression::As {
            expr: clone_expr_dag(src, expr, dst, body, remap),
            kind,
            convert,
        },
        naga::Expression::ArrayLength(expr) => {
            naga::Expression::ArrayLength(clone_expr_dag(src, expr, dst, body, remap))
        }
        naga::Expression::Math {
            fun,
            arg,
            arg1,
            arg2,
            arg3,
        } => naga::Expression::Math {
            fun,
            arg: clone_expr_dag(src, arg, dst, body, remap),
            arg1: arg1.map(|e| clone_expr_dag(src, e, dst, body, remap)),
            arg2: arg2.map(|e| clone_expr_dag(src, e, dst, body, remap)),
            arg3: arg3.map(|e| clone_expr_dag(src, e, dst, body, remap)),
        },
        other => other,
    };

    let needs_pre_emit = cloned.needs_pre_emit();
    let emit_start = dst.len();
    let new_handle = dst.append(cloned, span);
    if !needs_pre_emit {
        body.push(naga::Statement::Emit(dst.range_from(emit_start)), span);
    }
    remap.insert(handle, new_handle);
    new_handle
}

// Emits `((u64(v.y) << 32u) | u64(v.x))` and `Statement::Atomic { fun, result: None }` into `body`.
fn emit_pack_and_atomic_u64(
    expressions: &mut naga::Arena<naga::Expression>,
    body: &mut naga::Block,
    pointer: naga::Handle<naga::Expression>,
    val_vec2u: naga::Handle<naga::Expression>,
    fun: naga::AtomicFunction,
    span: naga::Span,
) {
    let shift_32 = expressions.append(naga::Expression::Literal(naga::Literal::U32(32)), span);

    let emit_start = expressions.len();
    let lo32 = expressions.append(
        naga::Expression::AccessIndex {
            base: val_vec2u,
            index: 0,
        },
        span,
    );
    let hi32 = expressions.append(
        naga::Expression::AccessIndex {
            base: val_vec2u,
            index: 1,
        },
        span,
    );
    let lo64 = expressions.append(
        naga::Expression::As {
            expr: lo32,
            kind: naga::ScalarKind::Uint,
            convert: Some(8),
        },
        span,
    );
    let hi64 = expressions.append(
        naga::Expression::As {
            expr: hi32,
            kind: naga::ScalarKind::Uint,
            convert: Some(8),
        },
        span,
    );
    let hi_shifted = expressions.append(
        naga::Expression::Binary {
            op: naga::BinaryOperator::ShiftLeft,
            left: hi64,
            right: shift_32,
        },
        span,
    );
    let val64 = expressions.append(
        naga::Expression::Binary {
            op: naga::BinaryOperator::InclusiveOr,
            left: hi_shifted,
            right: lo64,
        },
        span,
    );

    body.push(naga::Statement::Emit(expressions.range_from(emit_start)), span);
    body.push(
        naga::Statement::Atomic {
            pointer,
            fun,
            value: val64,
            result: None,
        },
        span,
    );
}

fn validate_direct_helper_call_args(
    module: &naga::Module,
    func: &naga::Function,
    ptr_arg: naga::Handle<naga::Expression>,
    val_arg: naga::Handle<naga::Expression>,
    marker_ty: naga::Handle<naga::Type>,
) -> Result<(), crate::WgslMessage> {
    let mut typifier = naga::front::Typifier::new();
    let ctx = naga::proc::ResolveContext::with_locals(
        module,
        &func.local_variables,
        &func.arguments,
    );
    typifier
        .grow(ptr_arg, &func.expressions, &ctx)
        .map_err(|_| wgsl_error("invalid atomicStoreMin/atomicStoreMax pointer argument"))?;
    typifier
        .grow(val_arg, &func.expressions, &ctx)
        .map_err(|_| wgsl_error("invalid atomicStoreMin/atomicStoreMax value argument"))?;

    match *typifier.get(ptr_arg, &module.types) {
        naga::TypeInner::Pointer { base, space } if base == marker_ty && is_rw_storage(space) => {}
        _ => {
            return Err(wgsl_error(
                "atomicStoreMin/atomicStoreMax first argument must be ptr<storage, atomic<vec2<u32>>, read_write>",
            ));
        }
    }

    match *typifier.get(val_arg, &module.types) {
        naga::TypeInner::Vector {
            size: naga::VectorSize::Bi,
            scalar: naga::Scalar::U32,
        } => Ok(()),
        _ => Err(wgsl_error(
            "atomicStoreMin/atomicStoreMax second argument must have type vec2<u32>",
        )),
    }
}

fn validate_direct_calls_in_block(
    module: &naga::Module,
    func: &naga::Function,
    block: &naga::Block,
    direct_helpers: &HashMap<naga::Handle<naga::Function>, naga::AtomicFunction>,
    marker_ty: naga::Handle<naga::Type>,
    errors: &mut Vec<crate::WgslMessage>,
) {
    for stmt in block.iter() {
        match stmt {
            naga::Statement::Call {
                function,
                arguments,
                result,
            } if direct_helpers.contains_key(function) => {
                if result.is_some() {
                    errors.push(wgsl_error(
                        "atomicStoreMin/atomicStoreMax does not return a value",
                    ));
                    continue;
                }
                if arguments.len() != 2 {
                    errors.push(wgsl_error(
                        "atomicStoreMin/atomicStoreMax requires exactly 2 arguments",
                    ));
                    continue;
                }
                if let Err(err) = validate_direct_helper_call_args(
                    module,
                    func,
                    arguments[0],
                    arguments[1],
                    marker_ty,
                ) {
                    errors.push(err);
                }
            }
            naga::Statement::Block(inner) => {
                validate_direct_calls_in_block(
                    module,
                    func,
                    inner,
                    direct_helpers,
                    marker_ty,
                    errors,
                );
            }
            naga::Statement::If { accept, reject, .. } => {
                validate_direct_calls_in_block(
                    module,
                    func,
                    accept,
                    direct_helpers,
                    marker_ty,
                    errors,
                );
                validate_direct_calls_in_block(
                    module,
                    func,
                    reject,
                    direct_helpers,
                    marker_ty,
                    errors,
                );
            }
            naga::Statement::Switch { cases, .. } => {
                for case in cases {
                    validate_direct_calls_in_block(
                        module,
                        func,
                        &case.body,
                        direct_helpers,
                        marker_ty,
                        errors,
                    );
                }
            }
            naga::Statement::Loop {
                body, continuing, ..
            } => {
                validate_direct_calls_in_block(
                    module,
                    func,
                    body,
                    direct_helpers,
                    marker_ty,
                    errors,
                );
                validate_direct_calls_in_block(
                    module,
                    func,
                    continuing,
                    direct_helpers,
                    marker_ty,
                    errors,
                );
            }
            _ => {}
        }
    }
}

fn fixup_layouts_containing_atomic_u64(
    module: &mut naga::Module,
    atomic_u64_ty: naga::Handle<naga::Type>,
) {
    let type_handles: Vec<naga::Handle<naga::Type>> =
        module.types.iter().map(|(h, _)| h).collect();

    for ty_handle in type_handles {
        if ty_handle == atomic_u64_ty
            || !type_contains_handle(module, ty_handle, atomic_u64_ty, &mut HashSet::new())
        {
            continue;
        }

        let mut layouter = naga::proc::Layouter::default();
        if layouter.update(module.to_ctx()).is_err() {
            continue;
        }

        let mut updated = module.types[ty_handle].clone();
        let mut changed = false;

        match &mut updated.inner {
            naga::TypeInner::Struct { members, span } => {
                let mut offset = 0u32;
                let mut struct_align = 1u32;
                for member in members.iter_mut() {
                    let layout = layouter[member.ty];
                    let align: u32 = layout.alignment * 1u32;
                    if align > struct_align {
                        struct_align = align;
                    }
                    let aligned = member.offset.max(offset).next_multiple_of(align);
                    if aligned != member.offset {
                        member.offset = aligned;
                        changed = true;
                    }
                    offset = aligned.saturating_add(layout.size);
                }
                let new_span = (*span).max(offset).next_multiple_of(struct_align);
                if new_span != *span {
                    *span = new_span;
                    changed = true;
                }
            }
            naga::TypeInner::Array { base, stride, .. } => {
                let layout = layouter[*base];
                let align: u32 = layout.alignment * 1u32;
                let new_stride = (*stride).max(layout.size).next_multiple_of(align);
                if new_stride != *stride {
                    *stride = new_stride;
                    changed = true;
                }
            }
            _ => {}
        }

        if changed && module.types.get(&updated).is_none() {
            module.types.replace(ty_handle, updated);
        }
    }
}

fn rewrite_direct_helper_calls_in_block(
    expressions: &mut naga::Arena<naga::Expression>,
    block: &mut naga::Block,
    direct_helpers: &HashMap<naga::Handle<naga::Function>, naga::AtomicFunction>,
) {
    let old_stmts: Vec<(naga::Statement, naga::Span)> =
        std::mem::take(block).span_into_iter().collect();
    let mut rebuilt = naga::Block::new();

    for (mut stmt, span) in old_stmts {
        if let naga::Statement::Call {
            function,
            ref arguments,
            result: None,
        } = stmt
        {
            if let Some(&atomic_fun) = direct_helpers.get(&function) {
                if arguments.len() == 2 {
                    emit_pack_and_atomic_u64(
                        expressions,
                        &mut rebuilt,
                        arguments[0],
                        arguments[1],
                        atomic_fun,
                        span,
                    );
                    continue;
                }
            }
        }

        match &mut stmt {
            naga::Statement::Block(inner) => {
                rewrite_direct_helper_calls_in_block(expressions, inner, direct_helpers);
            }
            naga::Statement::If { accept, reject, .. } => {
                rewrite_direct_helper_calls_in_block(expressions, accept, direct_helpers);
                rewrite_direct_helper_calls_in_block(expressions, reject, direct_helpers);
            }
            naga::Statement::Switch { cases, .. } => {
                for case in cases.iter_mut() {
                    rewrite_direct_helper_calls_in_block(
                        expressions,
                        &mut case.body,
                        direct_helpers,
                    );
                }
            }
            naga::Statement::Loop {
                body, continuing, ..
            } => {
                rewrite_direct_helper_calls_in_block(expressions, body, direct_helpers);
                rewrite_direct_helper_calls_in_block(expressions, continuing, direct_helpers);
            }
            _ => {}
        }

        rebuilt.push(stmt, span);
    }

    *block = rebuilt;
}

pub fn lower_ir(
    module: &mut naga::Module,
    ctx: &AtomicVec2uContext,
) -> Result<(), Vec<crate::WgslMessage>> {
    if !ctx.uses_atomic_vec2u {
        return Ok(());
    }

    let Some(marker_ty) = module
        .types
        .iter()
        .find_map(|(h, ty)| (ty.name.as_deref() == Some(MARKER_STRUCT_NAME)).then_some(h))
    else {
        return Ok(());
    };

    let mut errors: Vec<crate::WgslMessage> = Vec::new();

    // Validate address spaces: atomic<vec2<u32>> is only allowed in storage, read_write.
    for (_, gv) in module.global_variables.iter() {
        if type_contains_handle(module, gv.ty, marker_ty, &mut HashSet::new())
            && !is_rw_storage(gv.space)
        {
            errors.push(wgsl_error(
                "atomic<vec2<u32>> is only allowed in storage address space with read_write access",
            ));
        }
    }

    for (_, ty) in module.types.iter() {
        if let naga::TypeInner::Pointer { base, space } = ty.inner {
            if type_contains_handle(module, base, marker_ty, &mut HashSet::new())
                && !is_rw_storage(space)
            {
                errors.push(wgsl_error(
                    "atomic<vec2<u32>> pointer is only allowed in storage address space with read_write access",
                ));
            }
        }
    }

    for (_, func) in module.functions.iter() {
        for (_, lv) in func.local_variables.iter() {
            if type_contains_handle(module, lv.ty, marker_ty, &mut HashSet::new()) {
                errors.push(wgsl_error(
                    "atomic<vec2<u32>> is not allowed in function address space",
                ));
            }
        }
    }
    for ep in &module.entry_points {
        for (_, lv) in ep.function.local_variables.iter() {
            if type_contains_handle(module, lv.ty, marker_ty, &mut HashSet::new()) {
                errors.push(wgsl_error(
                    "atomic<vec2<u32>> is not allowed in function address space",
                ));
            }
        }
    }

    // Identify direct synthetic helpers and pointer-specialized clones (`*_ppN`).
    let mut direct_helpers: HashMap<naga::Handle<naga::Function>, naga::AtomicFunction> =
        HashMap::new();
    let mut specialized_helpers: HashMap<naga::Handle<naga::Function>, naga::AtomicFunction> =
        HashMap::new();

    for (h, func) in module.functions.iter() {
        let Some(name) = func.name.as_deref() else {
            continue;
        };
        if name == MIN_HELPER_NAME {
            direct_helpers.insert(h, naga::AtomicFunction::Min);
        } else if name == MAX_HELPER_NAME {
            direct_helpers.insert(h, naga::AtomicFunction::Max);
        } else if name.starts_with(MIN_HELPER_PP_PREFIX) {
            specialized_helpers.insert(h, naga::AtomicFunction::Min);
        } else if name.starts_with(MAX_HELPER_PP_PREFIX) {
            specialized_helpers.insert(h, naga::AtomicFunction::Max);
        }
    }

    // Validate stage restrictions: atomicStoreMin/atomicStoreMax are forbidden in vertex shaders.
    if !direct_helpers.is_empty() || !specialized_helpers.is_empty() {
        let mut call_graph: HashMap<naga::Handle<naga::Function>, Vec<naga::Handle<naga::Function>>> =
            HashMap::new();
        for (h, func) in module.functions.iter() {
            let mut callees = Vec::new();
            collect_called_functions(&func.body, &mut callees);
            call_graph.insert(h, callees);
        }

        for ep in &module.entry_points {
            if ep.stage != naga::ShaderStage::Vertex {
                continue;
            }
            let mut initial = Vec::new();
            collect_called_functions(&ep.function.body, &mut initial);
            let mut visited: HashSet<naga::Handle<naga::Function>> = HashSet::new();
            let mut queue: VecDeque<naga::Handle<naga::Function>> = initial.into_iter().collect();

            while let Some(callee) = queue.pop_front() {
                if !visited.insert(callee) {
                    continue;
                }
                if direct_helpers.contains_key(&callee) || specialized_helpers.contains_key(&callee)
                {
                    errors.push(wgsl_error(
                        "atomicStoreMin and atomicStoreMax are not allowed in vertex shader stage",
                    ));
                    break;
                }
                if let Some(next) = call_graph.get(&callee) {
                    queue.extend(next.iter().copied());
                }
            }
        }
    }

    // Validate direct helper call argument types before inlining removes the call signature.
    if !direct_helpers.is_empty() {
        for (h, func) in module.functions.iter() {
            if direct_helpers.contains_key(&h) {
                continue;
            }
            validate_direct_calls_in_block(
                module,
                func,
                &func.body,
                &direct_helpers,
                marker_ty,
                &mut errors,
            );
        }
        for ep in &module.entry_points {
            validate_direct_calls_in_block(
                module,
                &ep.function,
                &ep.function.body,
                &direct_helpers,
                marker_ty,
                &mut errors,
            );
        }
    }

    if !errors.is_empty() {
        return Err(errors);
    }

    // Lower specialized helper functions (`_pe_atomic_store_{min,max}_vec2u_ppN`)
    // into a single 64-bit `Statement::Atomic` with `result: None`.
    for (&fn_handle, &atomic_fun) in &specialized_helpers {
        let func = &module.functions[fn_handle];
        let Some(lo_ptr) = find_first_atomic_pointer(&func.body) else {
            return Err(vec![wgsl_error(
                "internal error: atomicStoreMin/Max helper missing atomic pointer",
            )]);
        };
        let target_ptr = match func.expressions[lo_ptr] {
            naga::Expression::AccessIndex { base, index: 0 } => base,
            _ => {
                return Err(vec![wgsl_error(
                    "internal error: unexpected atomicStoreMin/Max helper pointer shape",
                )]);
            }
        };

        let val_arg_idx = func
            .arguments
            .iter()
            .position(|a| a.name.as_deref() == Some("_v"))
            .or_else(|| {
                func.arguments.iter().position(|a| {
                    matches!(
                        module.types[a.ty].inner,
                        naga::TypeInner::Vector {
                            size: naga::VectorSize::Bi,
                            scalar: naga::Scalar::U32,
                        }
                    )
                })
            })
            .ok_or_else(|| {
                vec![wgsl_error(
                    "internal error: atomicStoreMin/Max helper missing vec2<u32> value parameter",
                )]
            })? as u32;

        let span = func.expressions.get_span(target_ptr);
        let mut new_expressions = naga::Arena::new();
        let mut new_body = naga::Block::new();
        let mut remap = HashMap::new();
        let new_target_ptr = clone_expr_dag(
            &func.expressions,
            target_ptr,
            &mut new_expressions,
            &mut new_body,
            &mut remap,
        );
        let val_expr = new_expressions.append(naga::Expression::FunctionArgument(val_arg_idx), span);
        emit_pack_and_atomic_u64(
            &mut new_expressions,
            &mut new_body,
            new_target_ptr,
            val_expr,
            atomic_fun,
            span,
        );

        let func_mut = &mut module.functions[fn_handle];
        func_mut.expressions = new_expressions;
        func_mut.named_expressions.clear();
        func_mut.local_variables.clear();
        func_mut.body = new_body;
    }

    // Inline any direct (un-specialized) calls to `_pe_atomic_store_{min,max}_vec2u`
    // and clear the synthetic helper bodies so Validator never sees storage pointer params.
    if !direct_helpers.is_empty() {
        let all_fns: Vec<naga::Handle<naga::Function>> =
            module.functions.iter().map(|(h, _)| h).collect();
        for fn_handle in all_fns {
            if direct_helpers.contains_key(&fn_handle) {
                continue;
            }
            let func = &mut module.functions[fn_handle];
            let mut body = std::mem::take(&mut func.body);
            rewrite_direct_helper_calls_in_block(&mut func.expressions, &mut body, &direct_helpers);
            func.body = body;
        }

        for ep in module.entry_points.iter_mut() {
            let mut body = std::mem::take(&mut ep.function.body);
            rewrite_direct_helper_calls_in_block(
                &mut ep.function.expressions,
                &mut body,
                &direct_helpers,
            );
            ep.function.body = body;
        }

        for &fn_handle in direct_helpers.keys() {
            let func = &mut module.functions[fn_handle];
            func.arguments.clear();
            func.expressions.clear();
            func.named_expressions.clear();
            func.local_variables.clear();
            func.body = naga::Block::new();
        }
    }

    // Replace `struct _pe_atomic_vec2u` in-place with `TypeInner::Atomic(Scalar::U64)`.
    // Both have 8-byte alignment and 8-byte size, so all outer struct offsets and array strides remain exact.
    let atomic_u64 = naga::Type {
        name: None,
        inner: naga::TypeInner::Atomic(naga::Scalar::U64),
    };
    let replacement = if module.types.get(&atomic_u64).is_none() {
        atomic_u64
    } else {
        naga::Type {
            name: Some(MARKER_STRUCT_NAME.to_string()),
            inner: naga::TypeInner::Atomic(naga::Scalar::U64),
        }
    };
    module.types.replace(marker_ty, replacement);
    fixup_layouts_containing_atomic_u64(module, marker_ty);

    Ok(())
}

#[cfg(test)]
mod tests {
    use super::*;
    use naga::back::spv;
    use naga::front::wgsl;
    use naga::valid::{ValidationFlags, Validator};

    fn compile_to_spirv(source: &str) -> Result<(Vec<u32>, AtomicVec2uContext), String> {
        let (preprocessed, ctx) = preprocess_source(source).map_err(|errs| {
            errs.into_iter()
                .map(|m| m.message)
                .collect::<Vec<_>>()
                .join("; ")
        })?;
        let mut module = wgsl::parse_str(&preprocessed).map_err(|e| format!("{e:?}"))?;
        lower_ir(&mut module, &ctx).map_err(|errs| {
            errs.into_iter()
                .map(|m| m.message)
                .collect::<Vec<_>>()
                .join("; ")
        })?;
        let caps = Capabilities::all().difference(Capabilities::SUBGROUP_VERTEX_STAGE)
            | extra_capabilities(&ctx);
        let info = Validator::new(ValidationFlags::all(), caps)
            .validate(&module)
            .map_err(|e| format!("{e:?}"))?;
        let mut options = spv::Options::default();
        options.lang_version = (1, 3);
        let words = spv::write_vec(&module, &info, &options, None).map_err(|e| format!("{e:?}"))?;
        Ok((words, ctx))
    }

    fn spirv_has_opcode(words: &[u32], opcode: u16) -> bool {
        let mut i = 5usize;
        while i < words.len() {
            let wc = (words[i] >> 16) as usize;
            let op = (words[i] & 0xFFFF) as u16;
            if wc == 0 || i + wc > words.len() {
                break;
            }
            if op == opcode {
                return true;
            }
            i += wc;
        }
        false
    }

    fn spirv_has_capability(words: &[u32], cap: u32) -> bool {
        const OP_CAPABILITY: u16 = 17;
        let mut i = 5usize;
        while i < words.len() {
            let wc = (words[i] >> 16) as usize;
            let op = (words[i] & 0xFFFF) as u16;
            if wc == 0 || i + wc > words.len() {
                break;
            }
            if op == OP_CAPABILITY && wc >= 2 && words[i + 1] == cap {
                return true;
            }
            i += wc;
        }
        false
    }

    #[test]
    fn emits_int64_atomics_and_umin_umax_in_spirv() {
        const CAP_INT64: u32 = 11;
        const CAP_INT64_ATOMICS: u32 = 12;
        const OP_SHIFT_LEFT_LOGICAL: u16 = 196;
        const OP_BITWISE_OR: u16 = 197;
        const OP_ATOMIC_UMIN: u16 = 237;
        const OP_ATOMIC_UMAX: u16 = 239;

        let min_src = r#"
enable atomic_vec2u_min_max;
@group(0) @binding(0) var<storage, read_write> output : atomic<vec2u>;
@compute @workgroup_size(1)
fn main(@builtin(global_invocation_id) gid : vec3<u32>) {
    atomicStoreMin(&output, vec2u(gid.x, gid.y));
}
"#;
        let (min_spv, ctx) = compile_to_spirv(min_src).expect("atomicStoreMin should compile");
        assert!(ctx.has_enable);
        assert!(ctx.uses_atomic_vec2u);
        assert!(spirv_has_capability(&min_spv, CAP_INT64));
        assert!(spirv_has_capability(&min_spv, CAP_INT64_ATOMICS));
        assert!(spirv_has_opcode(&min_spv, OP_SHIFT_LEFT_LOGICAL));
        assert!(spirv_has_opcode(&min_spv, OP_BITWISE_OR));
        assert!(spirv_has_opcode(&min_spv, OP_ATOMIC_UMIN));

        let max_src = r#"
enable atomic_vec2u_min_max;
@group(0) @binding(0) var<storage, read_write> output : atomic<vec2<u32>>;
@compute @workgroup_size(1)
fn main(@builtin(global_invocation_id) gid : vec3<u32>) {
    atomicStoreMax(&output, vec2(1, 2));
}
"#;
        let (max_spv, _) = compile_to_spirv(max_src).expect("atomicStoreMax should compile");
        assert!(spirv_has_capability(&max_spv, CAP_INT64));
        assert!(spirv_has_capability(&max_spv, CAP_INT64_ATOMICS));
        assert!(spirv_has_opcode(&max_spv, OP_ATOMIC_UMAX));
    }

    #[test]
    fn allows_fragment_stage_and_rejects_vertex_stage() {
        let frag_src = r#"
enable atomic_vec2u_min_max;
@group(0) @binding(0) var<storage, read_write> a : atomic<vec2u>;
@fragment fn main() -> @location(0) vec4<f32> {
    atomicStoreMin(&a, vec2u(1u, 1u));
    return vec4<f32>();
}
"#;
        compile_to_spirv(frag_src).expect("fragment stage should succeed");

        let vert_src = r#"
enable atomic_vec2u_min_max;
@group(0) @binding(0) var<storage, read_write> a : atomic<vec2u>;
@vertex fn vmain() -> @builtin(position) vec4<f32> {
    atomicStoreMax(&a, vec2u(1u, 1u));
    return vec4<f32>();
}
"#;
        assert!(compile_to_spirv(vert_src).is_err());
    }

    #[test]
    fn requires_enable_directive() {
        let missing = r#"
@group(0) @binding(0) var<storage, read_write> a : atomic<vec2u>;
fn foo() {
    atomicStoreMin(&a, vec2u(1u, 1u));
}
"#;
        assert!(compile_to_spirv(missing).is_err());

        let commented = r#"
// enable atomic_vec2u_min_max;
@group(0) @binding(0) var<storage, read_write> a : atomic<vec2u>;
fn foo() {
    atomicStoreMin(&a, vec2u(1u, 1u));
}
"#;
        assert!(compile_to_spirv(commented).is_err());

        let misplaced = r#"
@group(0) @binding(0) var<storage, read_write> a : atomic<vec2u>;
enable atomic_vec2u_min_max;
fn foo() {
    atomicStoreMin(&a, vec2u(1u, 1u));
}
"#;
        assert!(compile_to_spirv(misplaced).is_err());
    }

    #[test]
    fn enforces_address_space_and_access_mode() {
        for bad in [
            "enable atomic_vec2u_min_max;\nvar<workgroup> a : atomic<vec2u>;\nfn foo() { atomicStoreMin(&a, vec2u(1u, 1u)); }",
            "enable atomic_vec2u_min_max;\nstruct S { x: atomic<vec2u> }\nvar<workgroup> s : S;",
            "enable atomic_vec2u_min_max;\nstruct S { x: atomic<vec2u> }\nfn foo(p: ptr<workgroup, S>) {}",
            "enable atomic_vec2u_min_max;\n@group(0) @binding(0) var<storage, read> a : atomic<vec2u>;\nfn foo() { atomicStoreMin(&a, vec2u(1u, 1u)); }",
            "enable atomic_vec2u_min_max;\n@group(0) @binding(0) var<uniform> a : atomic<vec2u>;",
            "enable atomic_vec2u_min_max;\nvar<private> a : atomic<vec2u>;",
            "enable atomic_vec2u_min_max;\nfn foo() { var a : atomic<vec2u>; }",
        ] {
            assert!(compile_to_spirv(bad).is_err(), "expected failure for:\n{bad}");
        }
    }

    #[test]
    fn validates_value_and_pointer_types_and_void_return() {
        for bad in [
            "enable atomic_vec2u_min_max;\n@group(0) @binding(0) var<storage, read_write> a : atomic<vec2u>;\nfn foo() { atomicStoreMin(&a, vec2i(1i, 1i)); }",
            "enable atomic_vec2u_min_max;\n@group(0) @binding(0) var<storage, read_write> a : atomic<vec2u>;\nfn foo() { atomicStoreMin(&a, vec2f(1f, 1f)); }",
            "enable atomic_vec2u_min_max;\n@group(0) @binding(0) var<storage, read_write> a : atomic<vec2u>;\nfn foo() { atomicStoreMin(&a, 1u); }",
            "enable atomic_vec2u_min_max;\n@group(0) @binding(0) var<storage, read_write> a : atomic<vec2u>;\nfn foo() { atomicStoreMin(&a, vec2(1.0, 1.0)); }",
            "enable atomic_vec2u_min_max;\n@group(0) @binding(0) var<storage, read_write> a : atomic<vec2u>;\nfn foo() { let x = atomicStoreMin(&a, vec2u(1u, 1u)); }",
            "enable atomic_vec2u_min_max;\n@group(0) @binding(0) var<storage, read_write> a : vec2u;\nfn foo() { atomicStoreMin(&a, vec2u(1u, 1u)); }",
            "enable atomic_vec2u_min_max;\n@group(0) @binding(0) var<storage, read_write> a : atomic<u32>;\nfn foo() { atomicStoreMin(&a, vec2u(1u, 1u)); }",
            "enable atomic_vec2u_min_max;\n@group(0) @binding(0) var<storage, read_write> a : atomic<vec2u>;\nfn foo() { _ = atomicLoad(&a); }",
            "enable atomic_vec2u_min_max;\n@group(0) @binding(0) var<storage, read_write> a : atomic<vec2u>;\nfn foo() { _ = atomicMin(&a, vec2u(1u, 1u)); }",
        ] {
            assert!(compile_to_spirv(bad).is_err(), "expected failure for:\n{bad}");
        }
    }

    #[test]
    fn lowers_pointer_parameter_specialized_clone_with_array_index() {
        const OP_ATOMIC_UMIN: u16 = 237;
        let specialized_wgsl = r#"
@group(0) @binding(0) var<storage, read_write> arr : array<_pe_atomic_vec2u>;
struct _pe_atomic_vec2u {
    @align(8) lo: atomic<u32>,
    hi: atomic<u32>,
}
fn _pe_atomic_store_min_vec2u_pp0(_v: vec2<u32>, _ppi0: u32) {
    _ = atomicMin(&(*(&arr[_ppi0])).lo, _v.x);
    _ = atomicMin(&(*(&arr[_ppi0])).hi, _v.y);
}
@compute @workgroup_size(1)
fn main(@builtin(global_invocation_id) gid : vec3<u32>) {
    _pe_atomic_store_min_vec2u_pp0(vec2u(gid.x, gid.y), gid.x);
}
"#;
        let ctx = AtomicVec2uContext {
            has_enable: true,
            uses_atomic_vec2u: true,
        };
        let mut module = wgsl::parse_str(specialized_wgsl).expect("parse specialized");
        lower_ir(&mut module, &ctx).expect("lower_ir specialized");
        let caps = Capabilities::all().difference(Capabilities::SUBGROUP_VERTEX_STAGE)
            | extra_capabilities(&ctx);
        let info = Validator::new(ValidationFlags::all(), caps)
            .validate(&module)
            .expect("validate specialized");
        let mut options = spv::Options::default();
        options.lang_version = (1, 3);
        options.bounds_check_policies = naga::proc::BoundsCheckPolicies {
            index: naga::proc::BoundsCheckPolicy::Restrict,
            buffer: naga::proc::BoundsCheckPolicy::Restrict,
            image_load: naga::proc::BoundsCheckPolicy::Restrict,
            binding_array: naga::proc::BoundsCheckPolicy::Restrict,
        };
        let spv = spv::write_vec(&module, &info, &options, None).expect("write spirv");
        assert!(spirv_has_opcode(&spv, OP_ATOMIC_UMIN));
    }

    #[test]
    fn compiles_exact_cts_execution_shaders() {
        let min_cts = r#"
enable atomic_vec2u_min_max;
@group(0) @binding(0)
var<storage, read_write> output : atomic<vec2u>;

@compute @workgroup_size(64)
fn main(
    @builtin(global_invocation_id) global_invocation_id : vec3<u32>,
    ) {
    let reversal = vec2u(64 - global_invocation_id[0],
                         16 - global_invocation_id[1]);
  let id = reversal * vec2u(  3163 , 41609);

  // All invocations store to the same location
  atomicStoreMin(&output, id);
}
"#;
        let (min_spv, _) = compile_to_spirv(min_cts).expect("CTS atomicStoreMin shader");
        assert!(spirv_has_opcode(&min_spv, 237));

        let max_cts = r#"
enable atomic_vec2u_min_max;
@group(0) @binding(0)
var<storage, read_write> output : atomic<vec2u>;

@compute @workgroup_size(64)
fn main(
    @builtin(global_invocation_id) global_invocation_id : vec3<u32>,
    ) {
  let id = vec2u(global_invocation_id[0] * 3163 ,
                 global_invocation_id[1] * 41609);

  // All invocations store to the same location
  atomicStoreMax(&output, id);
}
"#;
        let (max_spv, _) = compile_to_spirv(max_cts).expect("CTS atomicStoreMax shader");
        assert!(spirv_has_opcode(&max_spv, 239));
    }

    #[test]
    fn leaves_standard_atomics_and_unused_enable_without_int64_caps() {
        let standard = r#"
@group(0) @binding(0) var<storage, read_write> a : atomic<u32>;
@compute @workgroup_size(1)
fn main() {
    _ = atomicMin(&a, 1u);
}
"#;
        let (spv, ctx) = compile_to_spirv(standard).expect("standard atomic<u32> should compile");
        assert!(!ctx.has_enable);
        assert!(!ctx.uses_atomic_vec2u);
        assert!(extra_capabilities(&ctx).is_empty());
        assert!(!spirv_has_capability(&spv, 12));

        let unused_enable = r#"
enable atomic_vec2u_min_max;
@compute @workgroup_size(1)
fn main() {}
"#;
        let (spv2, ctx2) = compile_to_spirv(unused_enable).expect("unused enable should compile");
        assert!(ctx2.has_enable);
        assert!(!ctx2.uses_atomic_vec2u);
        assert!(extra_capabilities(&ctx2).is_empty());
        assert!(!spirv_has_capability(&spv2, 12));
    }

    #[test]
    fn supports_aliases_trailing_commas_and_multi_enables() {
        let src = r#"
enable f16, atomic_vec2u_min_max,;
alias U = u32;
alias V2 = vec2<U>;
struct S {
    pad: u32,
    val: atomic<V2,>,
}
@group(0) @binding(0) var<storage, read_write> s : S;
@compute @workgroup_size(1)
fn main() {
    atomicStoreMax(&s.val, vec2(1, 2));
}
"#;
        let (spv, ctx) = compile_to_spirv(src).expect("aliases + trailing commas should compile");
        assert!(ctx.has_enable);
        assert!(ctx.uses_atomic_vec2u);
        assert!(spirv_has_opcode(&spv, 239));
    }
}
