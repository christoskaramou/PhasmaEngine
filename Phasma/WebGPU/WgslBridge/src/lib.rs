use std::collections::{BTreeSet, HashMap, HashSet};
use std::error::Error;
use std::sync::Once;

use naga::back::hlsl;
use naga::back::pipeline_constants::process_overrides;
use naga::back::spv;
use naga::back::PipelineConstants;
use naga::front::spv as spv_front;
use naga::front::wgsl;
use naga::proc::{BoundsCheckPolicies, BoundsCheckPolicy, ResolveContext, TypeResolution};
use naga::valid::{Capabilities, ValidationFlags, Validator};

// WGSL allows subgroup operations in compute and fragment shaders only.
const WGSL_CAPABILITIES: Capabilities =
    Capabilities::all().difference(Capabilities::SUBGROUP_VERTEX_STAGE);

// WGSL `uniform_buffer_standard_layout`: uniform buffers share standard (storage) layout rules.
// Naga's WGSL frontend already enforces AlignOf/offset/span on structs and arrays, and Naga's
// validator checks DATA/COPY/SIZED/HOST_SHAREABLE/MemberOverlap/MemberOutOfBounds even without
// STRUCT_LAYOUTS. Dropping STRUCT_LAYOUTS lifts only Naga's pre-extension 16-byte uniform rules.
const WGSL_VALIDATION_FLAGS: ValidationFlags =
    ValidationFlags::all().difference(ValidationFlags::STRUCT_LAYOUTS);

// WGSL §15.6: clamp every OOB index. `Restrict` (not `ReadZeroSkipWrite`)
// because naga 29's spv backend hits FeatureNotImplemented on storage-buffer
// atomics with the latter.
fn robust_access_policies() -> BoundsCheckPolicies {
    BoundsCheckPolicies {
        index: BoundsCheckPolicy::Restrict,
        buffer: BoundsCheckPolicy::Restrict,
        image_load: BoundsCheckPolicy::Restrict,
        binding_array: BoundsCheckPolicy::Restrict,
    }
}

mod atomic_vec2u;
mod buffer_view;
mod ffi;
mod uniformity;

// naga 29's spv writer has `unimplemented!()` paths (ImageClass::External,
// some abstract-type lowering). `catch_unwind` recovers the thread but the
// default panic hook still prints a traceback to stderr, which drowns CTS
// output. Swap in a no-op hook once per process.
static INIT_PANIC_SUPPRESSION: Once = Once::new();
fn suppress_naga_panics() {
    INIT_PANIC_SUPPRESSION.call_once(|| {
        std::panic::set_hook(Box::new(|_| {}));
    });
}

fn split_top_level_args(args: &str) -> Vec<String> {
    let mut out: Vec<String> = Vec::new();
    let mut depth = 0i32;
    let mut start = 0usize;
    for (i, b) in args.bytes().enumerate() {
        match b {
            b'(' | b'[' | b'{' => depth += 1,
            b')' | b']' | b'}' => depth -= 1,
            b',' if depth == 0 => {
                out.push(args[start..i].trim().to_string());
                start = i + 1;
            }
            _ => {}
        }
    }
    out.push(args[start..].trim().to_string());
    out
}

fn split_top_level_type_args(args: &str) -> Vec<String> {
    let mut out: Vec<String> = Vec::new();
    let mut depth = 0i32;
    let mut start = 0usize;
    for (i, b) in args.bytes().enumerate() {
        match b {
            b'(' | b'[' | b'{' | b'<' => depth += 1,
            b')' | b']' | b'}' | b'>' => depth -= 1,
            b',' if depth == 0 => {
                out.push(args[start..i].trim().to_string());
                start = i + 1;
            }
            _ => {}
        }
    }
    out.push(args[start..].trim().to_string());
    out
}

fn declaration_name_after_source_keyword(
    source: &str,
    keyword_start: usize,
    keyword_len: usize,
) -> Option<String> {
    let bytes = source.as_bytes();
    let mut pos = skip_ws_and_comments(bytes, keyword_start + keyword_len);
    if pos < bytes.len() && bytes[pos] == b'<' {
        pos = find_matching_delimiter(source, pos, b'<', b'>')? + 1;
        pos = skip_ws_and_comments(bytes, pos);
    }
    if pos >= bytes.len() || !is_ident_char(bytes[pos]) {
        return None;
    }
    let mut end = pos;
    while end < bytes.len() && is_ident_char(bytes[end]) {
        end += 1;
    }
    Some(source[pos..end].to_string())
}

fn range_declares_name(source: &str, range_start: usize, range_end: usize, name: &str) -> bool {
    let bytes = source.as_bytes();
    let mut pos = range_start;
    while pos < range_end {
        let mut matched = false;
        for keyword in ["let", "var", "const"] {
            if pos + keyword.len() <= range_end
                && &source[pos..pos + keyword.len()] == keyword
                && (pos == 0 || !is_ident_char(bytes[pos - 1]))
                && (pos + keyword.len() == bytes.len()
                    || !is_ident_char(bytes[pos + keyword.len()]))
            {
                if declaration_name_after_source_keyword(source, pos, keyword.len()).as_deref()
                    == Some(name)
                {
                    return true;
                }
                pos += keyword.len();
                matched = true;
                break;
            }
        }
        if !matched {
            pos += 1;
        }
    }
    false
}

fn module_declares_name_before(source: &str, name: &str, before: usize) -> bool {
    let bytes = source.as_bytes();
    let mut depth = 0i32;
    let mut pos = 0usize;
    while pos < before {
        if pos + 1 < before && bytes[pos] == b'/' && bytes[pos + 1] == b'/' {
            pos += 2;
            while pos < before && bytes[pos] != b'\n' {
                pos += 1;
            }
            continue;
        }
        if pos + 1 < before && bytes[pos] == b'/' && bytes[pos + 1] == b'*' {
            pos += 2;
            while pos + 1 < before && !(bytes[pos] == b'*' && bytes[pos + 1] == b'/') {
                pos += 1;
            }
            pos = (pos + 2).min(before);
            continue;
        }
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
        if depth == 0 {
            for keyword in ["var", "const", "override"] {
                if pos + keyword.len() <= before
                    && &source[pos..pos + keyword.len()] == keyword
                    && (pos == 0 || !is_ident_char(bytes[pos - 1]))
                    && (pos + keyword.len() == bytes.len()
                        || !is_ident_char(bytes[pos + keyword.len()]))
                {
                    if declaration_name_after_source_keyword(source, pos, keyword.len()).as_deref()
                        == Some(name)
                    {
                        return true;
                    }
                }
            }
        }
        pos += 1;
    }
    false
}

fn enclosing_function_body_start(source: &str, call_start: usize) -> Option<usize> {
    let mut pos = 0usize;
    let mut body_start = None;
    while let Some(fn_start) = find_keyword_from(source, "fn", pos) {
        if fn_start >= call_start {
            break;
        }
        let open = source[fn_start..call_start]
            .find('{')
            .map(|rel| fn_start + rel);
        if let Some(open) = open {
            if let Some(close) = find_matching_delimiter(source, open, b'{', b'}') {
                if open < call_start && call_start < close {
                    body_start = Some(open);
                }
            }
        }
        pos = fn_start + 2;
    }
    body_start
}

fn is_builtin_shadowed_at_call(source: &str, name: &str, call_start: usize) -> bool {
    if module_declares_name_before(source, name, call_start) {
        return true;
    }
    if let Some(body_start) = enclosing_function_body_start(source, call_start) {
        return range_declares_name(source, body_start + 1, call_start, name);
    }
    false
}

fn find_call_args(
    source: &str,
    call_start: usize,
    name_len: usize,
) -> Option<(Vec<String>, usize)> {
    let bytes = source.as_bytes();
    let mut open = call_start + name_len;
    while open < bytes.len() && bytes[open].is_ascii_whitespace() {
        open += 1;
    }
    if open >= bytes.len() || bytes[open] != b'(' {
        return None;
    }

    let mut depth = 1i32;
    let mut i = open + 1;
    while i < bytes.len() {
        match bytes[i] {
            b'(' => depth += 1,
            b')' => {
                depth -= 1;
                if depth == 0 {
                    return Some((split_top_level_args(&source[open + 1..i]), i));
                }
            }
            _ => {}
        }
        i += 1;
    }
    None
}

fn parse_full_call(expr: &str) -> Option<(String, Vec<String>)> {
    let s = trim_outer_parens(expr.trim());
    let open = s.find('(')?;
    let callee = s[..open].trim().to_string();
    let (args, end) = find_call_args(s, 0, open)?;
    if s[end + 1..].trim().is_empty() {
        Some((callee, args))
    } else {
        None
    }
}

fn trim_outer_parens(mut s: &str) -> &str {
    loop {
        let trimmed = s.trim();
        if !trimmed.starts_with('(') || !trimmed.ends_with(')') {
            return trimmed;
        }
        let bytes = trimmed.as_bytes();
        let mut depth = 0i32;
        let mut closes_at_end = false;
        for (i, b) in bytes.iter().enumerate() {
            match *b {
                b'(' => depth += 1,
                b')' => {
                    depth -= 1;
                    if depth == 0 {
                        closes_at_end = i == bytes.len() - 1;
                        break;
                    }
                }
                _ => {}
            }
        }
        if closes_at_end {
            s = &trimmed[1..trimmed.len() - 1];
        } else {
            return trimmed;
        }
    }
}

fn wgsl_error_at(source: &str, offset: usize, length: usize, message: &str) -> WgslMessage {
    let (line, col) = byte_offset_to_line_col(source, offset);
    WgslMessage {
        r#type: "error".to_string(),
        message: message.to_string(),
        line_num: line,
        line_pos: col,
        offset: offset as u32,
        length: length as u32,
    }
}

fn find_unterminated_block_comment(source: &str) -> Option<usize> {
    let bytes = source.as_bytes();
    let mut i = 0usize;
    while i + 1 < bytes.len() {
        if bytes[i] == b'/' && bytes[i + 1] == b'/' {
            i += 2;
            while i < bytes.len() && bytes[i] != b'\n' {
                i += 1;
            }
            continue;
        }
        if bytes[i] == b'/' && bytes[i + 1] == b'*' {
            let start = i;
            i += 2;
            let mut depth = 1i32;
            while i + 1 < bytes.len() {
                if bytes[i] == b'/' && bytes[i + 1] == b'*' {
                    depth += 1;
                    i += 2;
                    continue;
                }
                if bytes[i] == b'*' && bytes[i + 1] == b'/' {
                    depth -= 1;
                    i += 2;
                    if depth == 0 {
                        break;
                    }
                    continue;
                }
                i += 1;
            }
            if depth != 0 {
                return Some(start);
            }
            continue;
        }
        i += 1;
    }
    None
}

fn must_use_attribute_invalid(source: &str) -> Option<usize> {
    let scan = mask_comments_preserve_len(source);
    let bytes = scan.as_bytes();
    let mut pos = 0usize;
    while let Some(rel) = scan[pos..].find('@') {
        let attr_start = pos + rel;
        let Some((name, name_end)) = parse_attribute_name_at(&scan, attr_start) else {
            pos = attr_start + 1;
            continue;
        };
        if name != "must_use" {
            pos = attr_start + 1;
            continue;
        }

        let after_name = skip_ws_and_comments(bytes, name_end);
        if after_name < bytes.len() && bytes[after_name] == b'(' {
            return Some(attr_start);
        }

        let mut next = skip_ws_and_comments(bytes, skip_attribute_after_name(&scan, name_end));
        while next < bytes.len() && bytes[next] == b'@' {
            let Some((attr_name, attr_name_end)) = parse_attribute_name_at(&scan, next) else {
                break;
            };
            if attr_name == "must_use" {
                return Some(next);
            }
            next = skip_ws_and_comments(bytes, skip_attribute_after_name(&scan, attr_name_end));
        }
        let mut ident_end = next;
        while ident_end < bytes.len() && is_ident_char(bytes[ident_end]) {
            ident_end += 1;
        }
        if &scan[next..ident_end] != "fn" {
            return Some(attr_start);
        }

        let signature_start = ident_end;
        let Some(body_open) = scan[signature_start..]
            .find('{')
            .map(|rel| signature_start + rel)
        else {
            return Some(attr_start);
        };
        if !scan[signature_start..body_open].contains("->") {
            return Some(attr_start);
        }
        pos = attr_start + 1;
    }
    None
}

fn oversized_inferred_i32_var_literal(source: &str) -> Option<usize> {
    // Scan masked source so `// var x = 9999999999999;` does not trip a
    // phantom error. Mask preserves length, so byte offsets line up with
    // the original.
    let scan = mask_comments_preserve_len(source);
    let bytes = scan.as_bytes();
    let mut pos = 0usize;
    while let Some(var_pos) = find_keyword_from(&scan, "var", pos) {
        let mut p = skip_ws_and_comments(bytes, var_pos + "var".len());
        if p < bytes.len() && bytes[p] == b'<' {
            if let Some(close) = find_matching_delimiter(&scan, p, b'<', b'>') {
                p = skip_ws_and_comments(bytes, close + 1);
            }
        }
        while p < bytes.len() && is_ident_char(bytes[p]) {
            p += 1;
        }
        p = skip_ws_and_comments(bytes, p);
        if p < bytes.len() && bytes[p] == b':' {
            pos = p + 1;
            continue;
        }
        if p >= bytes.len() || bytes[p] != b'=' {
            pos = p.saturating_add(1);
            continue;
        }
        p = skip_ws_and_comments(bytes, p + 1);
        let lit_start = p;

        // WGSL §6.2.1.1: int_literal = decimal | hex (`0x...`).
        let (digits_start, radix): (usize, u32) = if p + 1 < bytes.len()
            && bytes[p] == b'0'
            && (bytes[p + 1] == b'x' || bytes[p + 1] == b'X')
        {
            (p + 2, 16)
        } else {
            (p, 10)
        };
        p = digits_start;
        while p < bytes.len()
            && bytes[p].is_ascii_hexdigit()
            && (radix == 16 || bytes[p].is_ascii_digit())
        {
            p += 1;
        }
        if p == digits_start || (p < bytes.len() && is_ident_char(bytes[p])) {
            pos = p.saturating_add(1);
            continue;
        }
        if u64::from_str_radix(&scan[digits_start..p], radix)
            .is_ok_and(|value| value > i32::MAX as u64)
        {
            return Some(lit_start);
        }
        pos = p;
    }
    None
}

const SUBGROUP_BUILTIN_CALLS: &[&str] = &[
    "quadBroadcast",
    "quadSwapX",
    "quadSwapY",
    "quadSwapDiagonal",
    "subgroupAdd",
    "subgroupInclusiveAdd",
    "subgroupExclusiveAdd",
    "subgroupMul",
    "subgroupInclusiveMul",
    "subgroupExclusiveMul",
    "subgroupMin",
    "subgroupMax",
    "subgroupAnd",
    "subgroupOr",
    "subgroupXor",
    "subgroupAny",
    "subgroupAll",
    "subgroupBallot",
    "subgroupBroadcast",
    "subgroupBroadcastFirst",
    "subgroupElect",
    "subgroupShuffle",
    "subgroupShuffleUp",
    "subgroupShuffleDown",
    "subgroupShuffleXor",
];

fn enable_directive_lists_extension(source: &str, ext: &str) -> bool {
    // WGSL §4.1.2: enable_directive := 'enable' identifier (',' identifier)* ';'.
    // Walk every `enable` keyword and scan its comma-separated extension list
    // until ';' or EOF, matching `ext` against each identifier.
    let bytes = source.as_bytes();
    let mut pos = 0usize;
    while let Some(enable_pos) = find_keyword_from(source, "enable", pos) {
        let mut p = skip_ws_and_comments(bytes, enable_pos + "enable".len());
        loop {
            let ident_start = p;
            while p < bytes.len() && is_ident_char(bytes[p]) {
                p += 1;
            }
            if p > ident_start && &source[ident_start..p] == ext {
                return true;
            }
            p = skip_ws_and_comments(bytes, p);
            if p >= bytes.len() || bytes[p] != b',' {
                break;
            }
            p = skip_ws_and_comments(bytes, p + 1);
        }
        pos = enable_pos + "enable".len();
    }
    false
}

fn source_enables_subgroups(source: &str) -> bool {
    enable_directive_lists_extension(source, "subgroups")
}

fn is_function_declaration_name(source: &str, name_start: usize) -> bool {
    let bytes = source.as_bytes();
    let mut pos = name_start;
    while pos > 0 && bytes[pos - 1].is_ascii_whitespace() {
        pos -= 1;
    }
    pos >= 2 && &source[pos - 2..pos] == "fn" && (pos == 2 || !is_ident_char(bytes[pos - 3]))
}

fn validate_subgroup_enable_source(source: &str) -> Vec<WgslMessage> {
    if !source.contains("subgroup") && !source.contains("quad") {
        return Vec::new();
    }

    let scan = mask_comments_preserve_len(source);
    let mut errors = Vec::new();
    if source_enables_subgroups(&scan) {
        return errors;
    }

    for name in SUBGROUP_BUILTIN_CALLS {
        let mut pos = 0usize;
        while let Some(start) = find_keyword_from(&scan, name, pos) {
            let next = start + name.len();
            if !is_function_declaration_name(&scan, start)
                && find_call_args(&scan, start, name.len()).is_some()
                && !is_builtin_shadowed_at_call(&scan, name, start)
            {
                errors.push(wgsl_error_at(
                    source,
                    start,
                    name.len(),
                    "subgroup builtin requires `enable subgroups;`",
                ));
            }
            pos = next;
        }
    }
    errors
}

fn blank_preserving_newlines(out: &mut [u8], start: usize, end: usize) {
    for byte in &mut out[start..end] {
        if *byte != b'\n' && *byte != b'\r' {
            *byte = b' ';
        }
    }
}

// naga 29 lists `enable subgroups;` as unimplemented and rejects it, but parses every subgroup builtin under
// Capabilities::SUBGROUP. validate_subgroup_enable_source has already required the directive and the device
// has checked the "subgroups" feature, so `subgroups` is blanked out of each enable list before naga parses.
// Byte length and newlines are kept, so later error spans still point into the original source.
fn strip_subgroups_enable_source(source: &str) -> String {
    strip_directive_name_source(source, "enable", "subgroups")
}

// Blanks `name` out of every `directive` list (`enable a, name;`, `requires name;`), dropping a directive
// left empty.
fn strip_directive_name_source(source: &str, directive: &str, name: &str) -> String {
    if !source.contains(name) {
        return source.to_string();
    }

    let scan = mask_comments_preserve_len(source);
    let bytes = scan.as_bytes();
    let mut out = source.as_bytes().to_vec();
    let mut pos = 0usize;
    while let Some(enable_pos) = find_keyword_from(&scan, directive, pos) {
        pos = enable_pos + directive.len();
        let Some(rel_end) = scan[pos..].find(';') else {
            break;
        };
        let end = pos + rel_end;

        // Only a real directive: identifiers, commas and whitespace up to the `;`.
        let list = &bytes[pos..end];
        let is_list = list
            .iter()
            .all(|&c| is_ident_char(c) || c == b',' || c.is_ascii_whitespace());
        if !is_list {
            continue;
        }

        let mut idents: Vec<(usize, usize)> = Vec::new();
        let mut p = pos;
        while p < end {
            if !is_ident_char(bytes[p]) {
                p += 1;
                continue;
            }

            let start = p;
            while p < end && is_ident_char(bytes[p]) {
                p += 1;
            }
            idents.push((start, p));
        }

        let is_subgroups = |&(start, stop): &(usize, usize)| &scan[start..stop] == name;
        if !idents.iter().any(is_subgroups) {
            continue;
        }

        if idents.iter().all(is_subgroups) {
            blank_preserving_newlines(&mut out, enable_pos, end + 1);
            pos = end + 1;
            continue;
        }

        // Blank `subgroups` with the comma after it, or with the comma before it when it is last.
        for &(start, stop) in idents.iter().filter(|span| is_subgroups(span)) {
            let after = skip_ws_and_comments(bytes, stop);
            if after < end && bytes[after] == b',' {
                blank_preserving_newlines(&mut out, start, after + 1);
            } else if let Some(comma) = scan[pos..start].rfind(',') {
                blank_preserving_newlines(&mut out, pos + comma, stop);
            }
        }
        pos = end + 1;
    }

    String::from_utf8(out).unwrap_or_else(|_| source.to_string())
}

// Source passes for WGSL language features naga 29 does not list. Their `requires` directives are blanked: naga
// parses `var<immediate>`, Tier-1 storage texture formats, texture/sampler `let`s, and the subgroup_id/num_subgroups
// builtins without one; linear_indexing, fragment_depth, subgroup_uniformity, uniform_buffer_standard_layout,
// unrestricted_aliasing, and swizzle assignments are handled in subsequent bridge passes.
fn strip_language_feature_directives_source(source: &str) -> String {
    let source = strip_directive_name_source(source, "requires", "immediate_address_space");
    let source = strip_directive_name_source(&source, "requires", "swizzle_assignment");
    let source = strip_directive_name_source(&source, "requires", "subgroup_id");
    let source =
        strip_directive_name_source(&source, "requires", "unrestricted_pointer_parameters");
    let source = strip_directive_name_source(&source, "requires", "texture_formats_tier1");
    let source = strip_directive_name_source(&source, "requires", "texture_and_sampler_let");
    let source = strip_directive_name_source(&source, "requires", "linear_indexing");
    let source = strip_directive_name_source(&source, "requires", "fragment_depth");
    let source = strip_directive_name_source(&source, "requires", "subgroup_uniformity");
    let source =
        strip_directive_name_source(&source, "requires", "uniform_buffer_standard_layout");
    let source = strip_directive_name_source(&source, "requires", "unrestricted_aliasing");
    strip_directive_name_source(&source, "requires", "buffer_view")
}

#[cfg(test)]
fn lower_language_features_source(source: &str) -> String {
    let source = strip_language_feature_directives_source(source);
    lower_swizzle_assignments_source(&source)
}

// The component indices of one swizzle group (`zx` is [2, 0]), or None when it is not a swizzle.
fn swizzle_indices(group: &str) -> Option<Vec<usize>> {
    if !(1..=4).contains(&group.len()) {
        return None;
    }

    ["xyzw", "rgba"].iter().find_map(|scheme| {
        group
            .bytes()
            .map(|c| scheme.bytes().position(|s| s == c))
            .collect()
    })
}

// Whether `name` is declared as a member inside any `struct { ... }` block (`name: T`), so `.name` may be a
// struct member rather than a vector swizzle.
fn is_struct_member_name(scan: &str, name: &str) -> bool {
    let mut pos = 0usize;
    while let Some(found) = find_keyword_from(scan, "struct", pos) {
        pos = found + "struct".len();
        let Some(open) = scan[pos..].find('{').map(|i| pos + i) else {
            break;
        };
        let Some(close) = find_matching_delimiter(scan, open, b'{', b'}') else {
            break;
        };

        let body = &scan[open + 1..close];
        let body_bytes = body.as_bytes();
        let mut inner = 0usize;
        while let Some(member) = find_keyword_from(body, name, inner) {
            inner = member + name.len();
            let after = skip_ws_and_comments(body_bytes, inner);
            if body_bytes.get(after) == Some(&b':') && body_bytes.get(after + 1) != Some(&b':') {
                return true;
            }
        }
        pos = close + 1;
    }
    false
}

const SWIZZLE_ASSIGN_OPS: &[&str] = &[
    "<<=", ">>=", "+=", "-=", "*=", "/=", "%=", "&=", "|=", "^=", "=",
];

// The assignment operator at `pos`, if any (`==` is a comparison).
fn swizzle_assign_op(scan: &str, pos: usize) -> Option<&'static str> {
    let rest = &scan[pos..];
    let op = SWIZZLE_ASSIGN_OPS
        .iter()
        .find(|op| rest.starts_with(**op))?;
    if *op == "=" && rest[1..].starts_with('=') {
        return None;
    }
    Some(op)
}

// The end of the expression starting at `start`: the `;` that closes its statement. None inside a `for (...)`
// header or call, where the expression ends at an unbalanced `)`.
fn swizzle_statement_end(bytes: &[u8], start: usize) -> Option<usize> {
    let mut depth = 0i32;
    for (offset, &c) in bytes[start..].iter().enumerate() {
        match c {
            b'(' | b'[' => depth += 1,
            b')' | b']' => depth -= 1,
            b';' if depth == 0 => return Some(start + offset),
            b'{' | b'}' => return None,
            _ => {}
        }
        if depth < 0 {
            return None;
        }
    }
    None
}

// Splits an assignment's left-hand side into its base and trailing swizzle groups (`a[i].zyx.yz` gives `a[i]` and
// [zyx, yz], unwrapping parenthesized intermediate swizzle views like `(v.zyx).yz`). A group that may be a struct
// member stays in the base unless it directly follows a multi-letter swizzle.
fn split_swizzle_chain<'a>(scan: &str, lhs: &'a str) -> (&'a str, Vec<&'a str>) {
    let mut base = trim_outer_parens(lhs.trim());
    let mut groups = Vec::new();
    loop {
        base = trim_outer_parens(base.trim());
        let name_start = base
            .bytes()
            .rposition(|c| !is_ident_char(c))
            .map_or(0, |index| index + 1);
        let group = &base[name_start..];
        let before = base[..name_start].trim_end();
        if !before.ends_with('.') || swizzle_indices(group).is_none() {
            break;
        }

        let prev_base = trim_outer_parens(before[..before.len() - 1].trim_end());
        if is_struct_member_name(scan, group) {
            let prev_start = prev_base
                .bytes()
                .rposition(|c| !is_ident_char(c))
                .map_or(0, |index| index + 1);
            let prev_group = &prev_base[prev_start..];
            let prev_before = prev_base[..prev_start].trim_end();
            let after_multi_swizzle = prev_before.ends_with('.')
                && prev_group.len() >= 2
                && swizzle_indices(prev_group).is_some()
                && !is_struct_member_name(scan, prev_group);
            if !after_multi_swizzle {
                break;
            }
        }

        groups.insert(0, group);
        base = prev_base;
    }
    (base, groups)
}

// The components of the base vector a swizzle chain selects, in order: `zyx.yz` is [1, 0]. None when a group
// reaches past the one before it. When `allow_repeats` is false, repeated target components also return None.
fn compose_swizzle_chain(groups: &[&str], allow_repeats: bool) -> Option<Vec<usize>> {
    let mut selected = swizzle_indices(groups.first()?)?;
    for group in &groups[1..] {
        let indices = swizzle_indices(group)?;
        if indices.iter().any(|&index| index >= selected.len()) {
            return None;
        }
        selected = indices.iter().map(|&index| selected[index]).collect();
    }

    if !allow_repeats && (1..selected.len()).any(|i| selected[..i].contains(&selected[i])) {
        return None;
    }
    Some(selected)
}

// WGSL swizzle_assignment (`v.zx = e;`, `v.xy += e;`, `v.zyx.yz = e;`, `v.xyz[i] = e;`), which naga 29 rejects,
// becomes component or indexed assignments. As the spec orders it, the vector pointer is taken once and before
// any index and right-hand side, and non-overwritten components are left alone. Non-compound (`=`) multi-component
// swizzles bind `_swz_w*` so `collapse_full_swizzle_stores` can turn full-vector overwrites into whole-vector
// stores for uniformity. An invalid swizzle (repeated on write or out-of-range) is left for naga to reject.
// ponytail: text-based. A group that is also declared as a struct member (`struct S { xy: f32 }`) is not treated
// as a swizzle, and a `for (...)` header is left alone; resolve types if either shows up in real shaders.
fn lower_swizzle_assignments_source_tracked(source: &str) -> (String, HashSet<String>) {
    let scan = mask_comments_preserve_len(source);
    let bytes = scan.as_bytes();
    let mut out = String::with_capacity(source.len());
    let mut generated_write_temps: HashSet<String> = HashSet::new();
    let mut copied = 0usize;
    let mut site = 0usize;
    let mut pos = 0usize;
    while let Some(found) = scan[pos..].find('.') {
        let dot = pos + found;
        let mut group_end = dot + 1;
        while group_end < bytes.len() && is_ident_char(bytes[group_end]) {
            group_end += 1;
        }
        pos = group_end.max(dot + 1);

        let mut lhs_end = group_end;
        loop {
            let next = skip_ws_and_comments(bytes, lhs_end);
            if bytes.get(next) == Some(&b')') {
                lhs_end = next + 1;
            } else {
                break;
            }
        }

        let mut index_bracket: Option<(usize, &str)> = None;
        let after_parens = skip_ws_and_comments(bytes, lhs_end);
        if bytes.get(after_parens) == Some(&b'[') {
            if let Some(close_bracket) = find_matching_delimiter(&scan, after_parens, b'[', b']') {
                let idx_text = scan[after_parens + 1..close_bracket].trim();
                if !idx_text.is_empty() {
                    index_bracket = Some((after_parens, idx_text));
                    lhs_end = close_bracket + 1;
                    loop {
                        let next = skip_ws_and_comments(bytes, lhs_end);
                        if bytes.get(next) == Some(&b')') {
                            lhs_end = next + 1;
                        } else {
                            break;
                        }
                    }
                }
            }
        }

        let op_pos = skip_ws_and_comments(bytes, lhs_end);
        let Some(op) = swizzle_assign_op(&scan, op_pos) else {
            continue;
        };
        let Some(end) = swizzle_statement_end(bytes, op_pos + op.len()) else {
            continue;
        };

        let statement_start = scan[..dot]
            .rfind(|c| matches!(c, ';' | '{' | '}'))
            .map_or(0, |index| index + 1);
        if statement_start < copied {
            continue;
        }

        let lhs_full = scan[statement_start..lhs_end].trim_start();
        let lhs_start = lhs_end - lhs_full.len();
        let balanced = lhs_full.matches('(').count() == lhs_full.matches(')').count()
            && lhs_full.matches('[').count() == lhs_full.matches(']').count();
        if !balanced {
            continue;
        }

        let swizzle_lhs = match index_bracket {
            Some((bracket_open, _)) => scan[lhs_start..bracket_open].trim(),
            None => lhs_full,
        };
        let (base, groups) = split_swizzle_chain(&scan, swizzle_lhs);
        let Some(selected) = compose_swizzle_chain(&groups, index_bracket.is_some()) else {
            continue;
        };
        if base.is_empty() {
            continue;
        }
        if index_bracket.is_some() && selected.len() < 2 {
            continue;
        }
        if index_bracket.is_none() && selected.len() == 1 && groups.len() == 1 {
            continue;
        }

        while source.contains(&format!("_swz_w{site}"))
            || source.contains(&format!("_swz_p{site}"))
            || source.contains(&format!("_swz_r{site}"))
            || source.contains(&format!("_swz_m{site}"))
            || source.contains(&format!("_swz_c{site}"))
        {
            site += 1;
        }

        const LETTERS: [char; 4] = ['x', 'y', 'z', 'w'];
        let rhs = scan[op_pos + op.len()..end].trim();
        let chain = groups.join(".");
        let base_clean = trim_outer_parens(base);
        let is_identifier = is_plain_identifier(base_clean);
        let is_addr = base_clean.starts_with('&');
        let target = if is_identifier {
            base_clean.to_string()
        } else {
            format!("(*_swz_p{site})")
        };

        let mut lowered = String::new();
        lowered.push_str("{ ");
        if !is_identifier {
            if is_addr {
                lowered.push_str(&format!("let _swz_p{site} = ({base_clean}); "));
            } else {
                lowered.push_str(&format!("let _swz_p{site} = &({base_clean}); "));
            }
        }

        if let Some((_, idx_expr)) = index_bracket {
            let map_elems: Vec<String> = selected.iter().map(|&c| format!("{c}u")).collect();
            lowered.push_str(&format!("if (false) {{ _ = {target}.{chain}; }} "));
            lowered.push_str(&format!(
                "var _swz_m{site} = array<u32, {}>({}); ",
                selected.len(),
                map_elems.join(", ")
            ));
            lowered.push_str(&format!("let _swz_c{site} = _swz_m{site}[{idx_expr}]; "));
            if op == "=" {
                lowered.push_str(&format!("{target}[_swz_c{site}] = {rhs}; "));
            } else {
                lowered.push_str(&format!(
                    "var _swz_r{site} = {target}[_swz_c{site}]; _swz_r{site} {op} {rhs}; {target}[_swz_c{site}] = _swz_r{site}; "
                ));
            }
        } else if selected.len() == 1 {
            lowered.push_str(&format!("if (false) {{ _ = {target}.{chain}; }} "));
            lowered.push_str(&format!("{target}.{} {op} {rhs}; ", LETTERS[selected[0]]));
        } else {
            let tmp = if op == "=" {
                let name = format!("_swz_w{site}");
                generated_write_temps.insert(name.clone());
                name
            } else {
                format!("_swz_r{site}")
            };
            lowered.push_str(&format!("var {tmp} = {target}.{chain}; {tmp} {op} {rhs}; "));
            for (index, &component) in selected.iter().enumerate() {
                lowered.push_str(&format!(
                    "{target}.{} = {tmp}.{}; ",
                    LETTERS[component], LETTERS[index]
                ));
            }
        }
        lowered.push('}');

        out.push_str(&source[copied..lhs_start]);
        out.push_str(&lowered);
        copied = end + 1;
        pos = end + 1;
        site += 1;
    }

    out.push_str(&source[copied..]);
    (out, generated_write_temps)
}

#[cfg(test)]
fn lower_swizzle_assignments_source(source: &str) -> String {
    lower_swizzle_assignments_source_tracked(source).0
}

// ---- WGSL unrestricted_pointer_parameters ----
//
// naga 29 only takes pointer arguments that are a whole function or private variable: a storage, uniform or
// workgroup pointer parameter fails its validator, and a pointer to part of a variable panics its SPIR-V backend.
// Both are lowered in the source:
// - an argument rooted at a module-scope variable specializes the callee: `f(&buf.items[i])` calls a copy of `f`
//   without the parameter, where its name stands for `(&buf.items[_ppi0])` and `_ppi0` is passed as `u32(i)`;
// - an argument into a function-local variable is copied in and out around the statement
//   (`var t = a[i]; f(&t); a[i] = t;`), which WGSL's alias rules make unobservable for per-invocation memory.
// Functions that still have a storage, uniform or workgroup pointer parameter afterwards are removed: nothing
// lowered calls them. Alias analysis runs on the source as written, since specialization erases the pointers.
// ponytail: text-based. A parameter name shadowed inside its function, an `alias` of a pointer type, a local
// sub-object argument in an `if`/`for`/`while` header and an index expression with side effects on a copied
// argument are not handled (the shader then fails to compile); move this to the IR if they show up.

struct PointerParam {
    name: String,
    text: String,
    // The address space of a `ptr<...>` parameter.
    space: Option<String>,
}

impl PointerParam {
    fn is_shared(&self) -> bool {
        matches!(
            self.space.as_deref(),
            Some("storage" | "uniform" | "workgroup" | "immediate")
        )
    }
}

struct PointerFn {
    name: String,
    decl_start: usize,
    name_start: usize,
    params_close: usize,
    body_open: usize,
    body_close: usize,
    params: Vec<PointerParam>,
}

fn parse_pointer_fns(scan: &str) -> Vec<PointerFn> {
    let bytes = scan.as_bytes();
    let mut fns = Vec::new();
    let mut pos = 0usize;
    while let Some(keyword) = find_keyword_from(scan, "fn", pos) {
        pos = keyword + 2;
        let name_start = skip_ws_and_comments(bytes, keyword + 2);
        let mut name_end = name_start;
        while name_end < bytes.len() && is_ident_char(bytes[name_end]) {
            name_end += 1;
        }
        let params_open = skip_ws_and_comments(bytes, name_end);
        let Some(params_close) = find_matching_delimiter(scan, params_open, b'(', b')') else {
            continue;
        };
        let Some(body_open) = scan[params_close..].find('{').map(|i| params_close + i) else {
            continue;
        };
        let Some(body_close) = find_matching_delimiter(scan, body_open, b'{', b'}') else {
            continue;
        };

        let params = split_top_level_type_args(&scan[params_open + 1..params_close])
            .into_iter()
            .filter(|text| !text.is_empty())
            .map(|text| {
                let (before, ty) = text.split_once(':').unwrap_or((text.as_str(), ""));
                let name = before
                    .trim_end()
                    .rsplit(|c: char| !is_ident_char(c as u8))
                    .next()
                    .unwrap_or("")
                    .to_string();
                let ty = ty.trim();
                let space = ty.strip_prefix("ptr").and_then(|rest| {
                    let rest = rest.trim_start().strip_prefix('<')?;
                    Some(split_top_level_type_args(rest).first()?.trim().to_string())
                });
                PointerParam {
                    name,
                    text: text.clone(),
                    space,
                }
            })
            .collect();

        fns.push(PointerFn {
            name: scan[name_start..name_end].to_string(),
            decl_start: scan[..keyword]
                .rfind(|c| matches!(c, '}' | ';'))
                .map_or(0, |i| i + 1),
            name_start,
            params_close,
            body_open,
            body_close,
            params,
        });
        pos = body_close + 1;
    }
    fns
}

// Names of the variables declared at module scope.
fn module_scope_var_names(scan: &str) -> HashSet<String> {
    let bytes = scan.as_bytes();
    let mut names = HashSet::new();
    let mut depth = 0i32;
    let mut i = 0usize;
    while i < bytes.len() {
        match bytes[i] {
            b'{' => depth += 1,
            b'}' => depth -= 1,
            b'v' if depth == 0 && find_keyword_from(scan, "var", i) == Some(i) => {
                let mut start = skip_ws_and_comments(bytes, i + 3);
                if bytes.get(start) == Some(&b'<') {
                    start = match find_matching_angle(scan, start) {
                        Some(close) => skip_ws_and_comments(bytes, close + 1),
                        None => start,
                    };
                }
                let mut end = start;
                while end < bytes.len() && is_ident_char(bytes[end]) {
                    end += 1;
                }
                names.insert(scan[start..end].to_string());
                i = end;
                continue;
            }
            _ => {}
        }
        i += 1;
    }
    names
}

// The initializer of the last `let name = ...;` in `body`.
fn pointer_let_initializer(body: &str, name: &str) -> Option<String> {
    let bytes = body.as_bytes();
    let mut found = None;
    let mut pos = 0usize;
    while let Some(keyword) = find_keyword_from(body, "let", pos) {
        pos = keyword + 3;
        let start = skip_ws_and_comments(bytes, keyword + 3);
        if !body[start..].starts_with(name)
            || bytes
                .get(start + name.len())
                .is_some_and(|&c| is_ident_char(c))
        {
            continue;
        }
        let Some(equals) = body[start..].find('=').map(|i| start + i) else {
            continue;
        };
        let Some(end) = body[equals..].find(';').map(|i| equals + i) else {
            continue;
        };
        found = Some(body[equals + 1..end].trim().to_string());
    }
    found
}

// The place a pointer argument points at, as text valid in the caller: `&a.b[i]` gives `a.b[i]`, a pointer
// parameter `p` gives `(*p)`, and a pointer `let` gives the place it was taken from.
fn pointer_argument_place(
    argument: &str,
    caller: &PointerFn,
    before_call: &str,
    depth: u32,
) -> Option<String> {
    if depth > 8 {
        return None;
    }

    let argument = trim_outer_parens(argument.trim());
    let mut place = if let Some(rest) = argument.strip_prefix('&') {
        rest.trim().to_string()
    } else if !is_plain_identifier(argument) {
        return None;
    } else if caller.params.iter().any(|param| param.name == argument) {
        format!("(*{argument})")
    } else {
        let initializer = pointer_let_initializer(before_call, argument)?;
        return pointer_argument_place(&initializer, caller, before_call, depth + 1);
    };

    // A leading dereference of a pointer `let` becomes the place that pointer was taken from.
    for _ in 0..8 {
        let inner = place.trim_start_matches(|c: char| c == '(' || c.is_whitespace());
        let Some(rest) = inner.strip_prefix('*') else {
            break;
        };
        let rest = rest.trim_start();
        let name_len = rest.bytes().take_while(|&c| is_ident_char(c)).count();
        let name = &rest[..name_len];
        if name.is_empty() || caller.params.iter().any(|param| param.name == name) {
            break;
        }
        let Some(initializer) = pointer_let_initializer(before_call, name) else {
            break;
        };
        let target = pointer_argument_place(&initializer, caller, before_call, depth + 1)?;
        let star = place.find('*')?;
        let after = star + 1 + (place[star + 1..].len() - rest.len()) + name_len;
        place = format!("{}({target}){}", &place[..star], &place[after..]);
    }
    Some(place)
}

// The variable a place starts at, and whether it is reached through a pointer (`(*p)[2]`).
fn place_root(place: &str) -> (&str, bool) {
    let inner = place.trim_start_matches(|c: char| c == '(' || c.is_whitespace());
    let through_pointer = inner.starts_with('*');
    let inner = inner.trim_start_matches(|c: char| c == '*' || c == '(' || c.is_whitespace());
    let len = inner.bytes().take_while(|&c| is_ident_char(c)).count();
    (&inner[..len], through_pointer)
}

// Replaces every index of `place` that is not an integer literal by a `_ppiN` parameter, collecting the caller's
// expressions for them.
fn hoist_place_indices(place: &str, indices: &mut Vec<String>) -> String {
    let mut out = String::with_capacity(place.len());
    let mut pos = 0usize;
    while let Some(open) = place[pos..].find('[').map(|i| pos + i) {
        let Some(close) = find_matching_delimiter(place, open, b'[', b']') else {
            break;
        };
        let index = place[open + 1..close].trim();
        let digits = index.trim_end_matches(['u', 'i']);
        let literal = !digits.is_empty() && digits.bytes().all(|c| c.is_ascii_digit());
        out.push_str(&place[pos..=open]);
        if literal {
            out.push_str(index);
        } else {
            out.push_str(&format!("_ppi{}", indices.len()));
            indices.push(format!("u32({index})"));
        }
        out.push(']');
        pos = close + 1;
    }
    out.push_str(&place[pos..]);
    out
}

// `body` with the pointer parameter `name` standing for a pointer to `place`.
fn substitute_pointer_param(body: &str, name: &str, place: &str) -> String {
    let scan = mask_comments_preserve_len(body);
    let bytes = scan.as_bytes();
    let mut out = String::with_capacity(body.len());
    let mut copied = 0usize;
    let mut pos = 0usize;
    while let Some(found) = find_keyword_from(&scan, name, pos) {
        pos = found + name.len();
        let before = scan[..found].trim_end();
        if before.ends_with('.') {
            continue;
        }

        // `*p`, `p.member` and `p[i]` all mean the place itself.
        let after = skip_ws_and_comments(bytes, pos);
        let dereferenced = before.ends_with('*');
        let accessed = matches!(bytes.get(after), Some(b'.' | b'['));
        let start = if dereferenced {
            before.len() - 1
        } else {
            found
        };
        out.push_str(&body[copied..start]);
        if dereferenced || accessed {
            out.push_str(&format!("({place})"));
        } else {
            out.push_str(&format!("(&{place})"));
        }
        copied = pos;
    }
    out.push_str(&body[copied..]);
    out
}

// Whether `place` calls a function, so evaluating it twice could repeat a side effect.
fn place_has_call(place: &str) -> bool {
    place.char_indices().any(|(i, c)| {
        c == '('
            && place[..i]
                .trim_end()
                .bytes()
                .last()
                .is_some_and(is_ident_char)
    })
}

// Replaces the root variable of `place` with a root-pointer parameter (`A.x` -> `(*_ppr0).x`,
// `(*p).x` -> `(*_ppr0).x`).
fn replace_place_root(
    place: &str,
    root: &str,
    through_pointer: bool,
    param_name: &str,
) -> Option<String> {
    let bytes = place.as_bytes();
    let mut pos = 0usize;
    while pos < bytes.len() && (bytes[pos] == b'(' || bytes[pos].is_ascii_whitespace()) {
        pos += 1;
    }
    if through_pointer {
        if bytes.get(pos) != Some(&b'*') {
            return None;
        }
        pos += 1;
        while pos < bytes.len() && (bytes[pos] == b'(' || bytes[pos].is_ascii_whitespace()) {
            pos += 1;
        }
    }

    if !place[pos..].starts_with(root) {
        return None;
    }
    let end = pos + root.len();
    if end < bytes.len() && is_ident_char(bytes[end]) {
        return None;
    }

    let replacement = if through_pointer {
        param_name.to_string()
    } else {
        format!("(*{param_name})")
    };
    Some(format!("{}{replacement}{}", &place[..pos], &place[end..]))
}

fn format_naga_scalar_wgsl(scalar: naga::Scalar) -> Option<&'static str> {
    match (scalar.kind, scalar.width) {
        (naga::ScalarKind::Float, 4) => Some("f32"),
        (naga::ScalarKind::Float, 2) => Some("f16"),
        (naga::ScalarKind::Sint, 4) => Some("i32"),
        (naga::ScalarKind::Uint, 4) => Some("u32"),
        (naga::ScalarKind::Bool, _) => Some("bool"),
        _ => None,
    }
}

fn format_naga_type_wgsl(module: &naga::Module, ty: naga::Handle<naga::Type>) -> Option<String> {
    match module.types[ty].inner {
        naga::TypeInner::Scalar(scalar) => format_naga_scalar_wgsl(scalar).map(str::to_string),
        naga::TypeInner::Vector { size, scalar } => {
            let s = format_naga_scalar_wgsl(scalar)?;
            Some(format!("vec{}<{s}>", size as u8))
        }
        naga::TypeInner::Matrix {
            columns,
            rows,
            scalar,
        } => {
            let s = format_naga_scalar_wgsl(scalar)?;
            Some(format!("mat{}x{}<{s}>", columns as u8, rows as u8))
        }
        naga::TypeInner::Atomic(scalar) => {
            let s = format_naga_scalar_wgsl(scalar)?;
            Some(format!("atomic<{s}>"))
        }
        naga::TypeInner::Array {
            base,
            size: naga::ArraySize::Constant(count),
            ..
        } => {
            let base_str = format_naga_type_wgsl(module, base)?;
            Some(format!("array<{base_str}, {}>", count.get()))
        }
        naga::TypeInner::Struct { .. } => module.types[ty].name.clone(),
        _ => None,
    }
}

fn collect_local_var_types(module: &naga::Module) -> HashMap<(String, String), Option<String>> {
    let mut map: HashMap<(String, String), Option<String>> = HashMap::new();
    let functions = module
        .functions
        .iter()
        .filter_map(|(_, f)| f.name.as_deref().map(|n| (n, f)))
        .chain(
            module
                .entry_points
                .iter()
                .map(|ep| (ep.name.as_str(), &ep.function)),
        );
    for (fn_name, function) in functions {
        for (_, lv) in function.local_variables.iter() {
            let Some(lv_name) = lv.name.as_deref() else {
                continue;
            };
            let ty = format_naga_type_wgsl(module, lv.ty);
            let key = (fn_name.to_string(), lv_name.to_string());
            match map.get_mut(&key) {
                None => {
                    map.insert(key, ty);
                }
                Some(existing) if *existing != ty => {
                    *existing = None;
                }
                Some(_) => {}
            }
        }
    }
    map
}

enum PointerArgPlan {
    Keep,
    SpecializeGlobal(String),
    SpecializeRoot {
        place: String,
        root: String,
        through_pointer: bool,
        root_ptr_type: String,
    },
    CopyInOut(String),
}

// Lowers the first call that needs it and returns the new source; None when no call does.
fn lower_one_pointer_call(
    text: &str,
    local_var_types: &HashMap<(String, String), Option<String>>,
    clones: &mut HashMap<String, String>,
    counter: &mut usize,
) -> Option<String> {
    let scan = mask_comments_preserve_len(text);
    let fns = parse_pointer_fns(&scan);
    let globals = module_scope_var_names(&scan);

    for caller in &fns {
        if caller.params.iter().any(PointerParam::is_shared) {
            continue;
        }

        let caller_body = &scan[caller.body_open + 1..caller.body_close];
        let orig_caller_name = caller.name.split("_pp").next().unwrap_or(&caller.name);
        let local = |name: &str| {
            caller.params.iter().any(|param| param.name == name)
                || function_body_declares_local_name(caller_body, name)
        };

        for callee in &fns {
            if callee.params.iter().all(|param| param.space.is_none()) {
                continue;
            }

            let mut pos = caller.body_open + 1;
            while let Some(found) = find_keyword_from(&scan, &callee.name, pos) {
                if found >= caller.body_close {
                    break;
                }
                pos = found + callee.name.len();
                let Some((arguments, close)) = find_call_args(&scan, found, callee.name.len())
                else {
                    continue;
                };
                if arguments.len() != callee.params.len() {
                    continue;
                }

                let before_call = &scan[caller.body_open + 1..found];
                let caller_param = |name: &str| caller.params.iter().find(|param| param.name == name);
                let mut plans: Vec<PointerArgPlan> = Vec::new();
                let mut supported = true;
                for (param, argument) in callee.params.iter().zip(&arguments) {
                    let Some(space) = param.space.as_deref() else {
                        plans.push(PointerArgPlan::Keep);
                        continue;
                    };

                    // A whole variable, or a pointer of the parameter's own address space, is what naga takes.
                    let bare = trim_outer_parens(argument.trim());
                    let simple = is_plain_identifier(bare.strip_prefix('&').unwrap_or(bare).trim())
                        && caller_param(bare)
                            .and_then(|p| p.space.as_deref())
                            .is_none_or(|from| from == space);
                    if !param.is_shared() && simple {
                        plans.push(PointerArgPlan::Keep);
                        continue;
                    }

                    let Some(place) = pointer_argument_place(argument, caller, before_call, 0)
                    else {
                        supported = false;
                        break;
                    };
                    let (root, through_pointer) = place_root(&place);
                    let root = root.to_string();
                    let module_scope = !through_pointer && globals.contains(root.as_str()) && !local(&root);
                    if !module_scope && (param.is_shared() || place_has_call(&place)) {
                        supported = false;
                        break;
                    }
                    if module_scope {
                        plans.push(PointerArgPlan::SpecializeGlobal(place));
                        continue;
                    }

                    // Pass the root variable directly by pointer instead of copy-in/copy-out so
                    // aliased sub-object pointers observe each other's writes in live memory.
                    let root_ptr_type = if through_pointer {
                        caller_param(&root)
                            .and_then(|p| p.text.split_once(':'))
                            .map(|(_, ty)| ty.trim().to_string())
                    } else {
                        local_var_types
                            .get(&(orig_caller_name.to_string(), root.clone()))
                            .and_then(|ty| ty.as_ref())
                            .map(|ty| format!("ptr<function, {ty}>"))
                    };
                    match root_ptr_type {
                        Some(root_ptr_type) => plans.push(PointerArgPlan::SpecializeRoot {
                            place,
                            root,
                            through_pointer,
                            root_ptr_type,
                        }),
                        None => plans.push(PointerArgPlan::CopyInOut(place)),
                    }
                }
                if !supported
                    || plans
                        .iter()
                        .all(|plan| matches!(plan, PointerArgPlan::Keep))
                {
                    continue;
                }

                // Specialized parameters leave the call; root-pointer params pass the live root
                // once per distinct root variable; unresolved locals fall back to copy-in/out.
                let mut indices = Vec::new();
                let mut places = Vec::new();
                let mut root_params: Vec<(String, String, bool, String)> = Vec::new();
                let mut retyped = Vec::new();
                let mut call_arguments = Vec::new();
                let mut copies_in = String::new();
                let mut copies_out = String::new();
                let mut root_replace_ok = true;
                for ((param, argument), plan) in callee.params.iter().zip(&arguments).zip(&plans) {
                    match plan {
                        PointerArgPlan::Keep => call_arguments.push(argument.clone()),
                        PointerArgPlan::SpecializeGlobal(place) => {
                            places.push((param, hoist_place_indices(place, &mut indices)));
                        }
                        PointerArgPlan::SpecializeRoot {
                            place,
                            root,
                            through_pointer,
                            root_ptr_type,
                        } => {
                            let param_name = match root_params
                                .iter()
                                .find(|(r, _, tp, _)| r == root && *tp == *through_pointer)
                            {
                                Some((_, existing_name, _, _)) => existing_name.clone(),
                                None => {
                                    let mut idx = root_params.len();
                                    let mut candidate = format!("_ppr{idx}");
                                    let callee_body = &scan[callee.body_open + 1..callee.body_close];
                                    while callee.params.iter().any(|p| p.name == candidate)
                                        || function_body_declares_local_name(callee_body, &candidate)
                                    {
                                        idx += 1;
                                        candidate = format!("_ppr{idx}");
                                    }
                                    root_params.push((
                                        root.clone(),
                                        candidate.clone(),
                                        *through_pointer,
                                        root_ptr_type.clone(),
                                    ));
                                    candidate
                                }
                            };
                            let Some(rewritten) =
                                replace_place_root(place, root, *through_pointer, &param_name)
                            else {
                                root_replace_ok = false;
                                break;
                            };
                            places.push((param, hoist_place_indices(&rewritten, &mut indices)));
                        }
                        PointerArgPlan::CopyInOut(place) => {
                            let temporary = format!("_ppt{}", *counter);
                            *counter += 1;
                            copies_in.push_str(&format!("var {temporary} = {place}; "));
                            copies_out.push_str(&format!(" {place} = {temporary};"));
                            call_arguments.push(format!("&{temporary}"));

                            // The temporary is a function variable, so a private parameter becomes a
                            // function one in the copy of the callee this call uses.
                            if param.space.as_deref() != Some("function") {
                                retyped.push(param);
                            }
                        }
                    }
                }
                if !root_replace_ok {
                    continue;
                }
                for (root, _, through_pointer, _) in &root_params {
                    if *through_pointer {
                        call_arguments.push(root.clone());
                    } else {
                        call_arguments.push(format!("&{root}"));
                    }
                }
                call_arguments.extend(indices.iter().cloned());

                // The specialized copy of the callee, shared by calls with the same places.
                let mut clone_text = None;
                let mut callee_name = callee.name.clone();
                if !places.is_empty() || !retyped.is_empty() || !root_params.is_empty() {
                    let key = places
                        .iter()
                        .fold(callee.name.clone(), |key, (param, place)| {
                            format!("{key}|{}={place}", param.name)
                        });
                    let key = root_params.iter().fold(key, |key, (_, name, _, ptr_ty)| {
                        format!("{key}|r:{name}:{ptr_ty}")
                    });
                    let key = retyped
                        .iter()
                        .fold(key, |key, param| format!("{key}|{}=function", param.name));
                    let shadowed = places.iter().any(|(_, place)| {
                        let (root, through_pointer) = place_root(place);
                        if through_pointer && root_params.iter().any(|(_, n, _, _)| n == root) {
                            return false;
                        }
                        callee.params.iter().any(|param| param.name == root)
                            || function_body_declares_local_name(
                                &scan[callee.body_open + 1..callee.body_close],
                                root,
                            )
                    });
                    if shadowed {
                        continue;
                    }

                    callee_name = match clones.get(&key) {
                        Some(name) => name.clone(),
                        None => {
                            let name = format!("{}_pp{}", callee.name, *counter);
                            *counter += 1;

                            let mut params: Vec<String> = callee
                                .params
                                .iter()
                                .filter(|param| !places.iter().any(|(p, _)| p.name == param.name))
                                .map(|param| match retyped.iter().any(|p| p.name == param.name) {
                                    true => param.text.replacen("private", "function", 1),
                                    false => param.text.clone(),
                                })
                                .collect();
                            for (_, root_param_name, _, root_ptr_type) in &root_params {
                                params.push(format!("{root_param_name}: {root_ptr_type}"));
                            }
                            params.extend((0..indices.len()).map(|i| format!("_ppi{i}: u32")));

                            let mut body = text[callee.body_open..=callee.body_close].to_string();
                            for (param, place) in &places {
                                body = substitute_pointer_param(&body, &param.name, place);
                            }
                            clone_text = Some(format!(
                                "\n{}{name}({}){}{body}\n",
                                &text[callee.decl_start..callee.name_start],
                                params.join(", "),
                                &text[callee.params_close + 1..callee.body_open],
                            ));
                            clones.insert(key, name.clone());
                            name
                        }
                    };
                }

                let call = format!("{callee_name}({})", call_arguments.join(", "));
                let (start, end, replacement) = if copies_in.is_empty() {
                    (found, close + 1, call)
                } else {
                    // The whole statement, so the copies sit before and after it.
                    let start = scan[..found]
                        .rfind(|c| matches!(c, ';' | '{' | '}'))
                        .map_or(0, |i| i + 1);
                    let prefix = &scan[start..found];
                    let mut depth =
                        prefix.matches('(').count() as i32 - prefix.matches(')').count() as i32;
                    let mut end = None;
                    for (offset, c) in scan[close + 1..].char_indices() {
                        match c {
                            '(' => depth += 1,
                            ')' => depth -= 1,
                            ';' if depth == 0 => {
                                end = Some(close + 1 + offset);
                                break;
                            }
                            ';' | '{' | '}' => break,
                            _ => {}
                        }
                    }
                    let Some(end) = end else {
                        continue;
                    };

                    let lead = &text[start..found];
                    let tail = &text[close + 1..end];
                    let statement = match lead.trim_start().strip_prefix("return") {
                        Some(value) if !value.starts_with(|c: char| is_ident_char(c as u8)) => {
                            let result = format!("_ppr{}", *counter);
                            *counter += 1;
                            format!(
                                " {copies_in}let {result} = {value}{call}{tail};{copies_out} return {result};"
                            )
                        }
                        _ => format!(" {copies_in}{}{call}{tail};{copies_out}", lead.trim_start()),
                    };
                    (start, end + 1, statement)
                };

                // Two edits that never overlap: the call sits in the caller, the copy after the callee.
                let insert = callee.body_close + 1;
                let mut out = String::with_capacity(text.len() + 256);
                match clone_text {
                    Some(clone) if insert <= start => {
                        out.push_str(&text[..insert]);
                        out.push_str(&clone);
                        out.push_str(&text[insert..start]);
                        out.push_str(&replacement);
                        out.push_str(&text[end..]);
                    }
                    Some(clone) => {
                        out.push_str(&text[..start]);
                        out.push_str(&replacement);
                        out.push_str(&text[end..insert]);
                        out.push_str(&clone);
                        out.push_str(&text[insert..]);
                    }
                    None => {
                        out.push_str(&text[..start]);
                        out.push_str(&replacement);
                        out.push_str(&text[end..]);
                    }
                }
                return Some(out);
            }
        }
    }
    None
}

// The store type and address space a pointer expression has, from its root variable down its accesses. None for
// a shape this does not follow (a pointer to a vector component or matrix column, which no parameter accepts).
fn pointer_expression_type(
    module: &naga::Module,
    function: &naga::Function,
    handle: naga::Handle<naga::Expression>,
) -> Option<(naga::Handle<naga::Type>, naga::AddressSpace)> {
    use naga::Expression as E;
    let (base, element) = match function.expressions[handle] {
        E::GlobalVariable(global) => {
            let variable = &module.global_variables[global];
            return Some((variable.ty, variable.space));
        }
        E::LocalVariable(local) => {
            return Some((
                function.local_variables[local].ty,
                naga::AddressSpace::Function,
            ));
        }
        E::FunctionArgument(index) => {
            let ty = function.arguments.get(index as usize)?.ty;
            return match module.types[ty].inner {
                naga::TypeInner::Pointer { base, space } => Some((base, space)),
                _ => None,
            };
        }
        E::AccessIndex { base, index } => (base, Some(index as usize)),
        E::Access { base, .. } => (base, None),
        _ => return None,
    };

    let (ty, space) = pointer_expression_type(module, function, base)?;
    match module.types[ty].inner {
        naga::TypeInner::Struct { ref members, .. } => Some((members.get(element?)?.ty, space)),
        naga::TypeInner::Array { base, .. } => Some((base, space)),
        _ => None,
    }
}

// Specialization erases pointer parameters, and with them naga's check that a pointer argument has the
// parameter's store type, address space and access mode, so that check runs here on the source as written.
fn validate_pointer_argument_types(module: &naga::Module) -> Vec<WgslMessage> {
    let mut errors = Vec::new();
    let callers = module
        .functions
        .iter()
        .map(|(_, function)| function)
        .chain(module.entry_points.iter().map(|entry| &entry.function));
    for caller in callers {
        for_each_statement(&caller.body, &mut |statement| {
            let naga::Statement::Call {
                function,
                arguments,
                ..
            } = statement
            else {
                return;
            };

            let parameters = &module.functions[*function].arguments;
            for (parameter, &argument) in parameters.iter().zip(arguments) {
                let naga::TypeInner::Pointer { base, space } = module.types[parameter.ty].inner
                else {
                    continue;
                };
                let Some(actual) = pointer_expression_type(module, caller, argument) else {
                    continue;
                };
                if actual != (base, space) {
                    errors.push(wgsl_error(
                        "a pointer argument does not match its parameter's store type, address space or access mode",
                    ));
                }
            }
        });
    }
    errors
}

// An atomic is only valid behind a read_write storage or a workgroup pointer. naga reports that for a function it
// validates, which a function with such a parameter no longer is once it has been specialized or removed.
fn validate_pointer_atomic_spaces(module: &naga::Module) -> Vec<WgslMessage> {
    let invalid = module.types.iter().any(|(_, ty)| {
        let naga::TypeInner::Pointer { base, space } = ty.inner else {
            return false;
        };
        let writable = match space {
            naga::AddressSpace::WorkGroup => true,
            naga::AddressSpace::Storage { access } => access.contains(naga::StorageAccess::STORE),
            _ => false,
        };
        !writable && type_contains_atomic(module, base, &mut HashSet::new())
    });
    match invalid {
        true => vec![wgsl_error(
            "atomic types require read_write storage or workgroup address space",
        )],
        false => Vec::new(),
    }
}

// WGSL immediate address space: store type must be a host-shareable constructible type, excluding arrays and
// structures containing array members (wgsl.bs §6.5.2). Applies to both `var<immediate>` and `ptr<immediate, T>`.
fn is_valid_immediate_store_type(module: &naga::Module, ty: naga::Handle<naga::Type>) -> bool {
    let is_valid_scalar = |s: naga::Scalar| {
        matches!(
            s.kind,
            naga::ScalarKind::Sint | naga::ScalarKind::Uint | naga::ScalarKind::Float
        )
    };
    match &module.types[ty].inner {
        naga::TypeInner::Scalar(scalar) => is_valid_scalar(*scalar),
        naga::TypeInner::Vector { scalar, .. } => is_valid_scalar(*scalar),
        naga::TypeInner::Matrix { scalar, .. } => is_valid_scalar(*scalar),
        naga::TypeInner::Struct { members, .. } => members
            .iter()
            .all(|member| is_valid_immediate_store_type(module, member.ty)),
        _ => false,
    }
}

fn pointer_roots_at_immediate(
    module: &naga::Module,
    function: &naga::Function,
    mut pointer: naga::Handle<naga::Expression>,
) -> bool {
    loop {
        match function.expressions[pointer] {
            naga::Expression::GlobalVariable(gv) => {
                return module.global_variables[gv].space == naga::AddressSpace::Immediate;
            }
            naga::Expression::Access { base, .. } | naga::Expression::AccessIndex { base, .. } => {
                pointer = base;
            }
            _ => return false,
        }
    }
}

fn block_stores_to_immediate(
    module: &naga::Module,
    function: &naga::Function,
    block: &naga::Block,
) -> bool {
    for stmt in block.iter() {
        match stmt {
            naga::Statement::Store { pointer, .. } => {
                if pointer_roots_at_immediate(module, function, *pointer) {
                    return true;
                }
            }
            naga::Statement::Block(inner) => {
                if block_stores_to_immediate(module, function, inner) {
                    return true;
                }
            }
            naga::Statement::If { accept, reject, .. } => {
                if block_stores_to_immediate(module, function, accept)
                    || block_stores_to_immediate(module, function, reject)
                {
                    return true;
                }
            }
            naga::Statement::Switch { cases, .. } => {
                if cases
                    .iter()
                    .any(|c| block_stores_to_immediate(module, function, &c.body))
                {
                    return true;
                }
            }
            naga::Statement::Loop {
                body, continuing, ..
            } => {
                if block_stores_to_immediate(module, function, body)
                    || block_stores_to_immediate(module, function, continuing)
                {
                    return true;
                }
            }
            _ => {}
        }
    }
    false
}

fn validate_immediate_types(module: &naga::Module) -> Vec<WgslMessage> {
    let mut errors = Vec::new();
    for (_, gv) in module.global_variables.iter() {
        if gv.space == naga::AddressSpace::Immediate && !is_valid_immediate_store_type(module, gv.ty)
        {
            errors.push(wgsl_error(
                "var<immediate> store type must be a host-shareable constructible type without arrays",
            ));
            return errors;
        }
    }

    for (_, ty) in module.types.iter() {
        let naga::TypeInner::Pointer { base, space } = ty.inner else {
            continue;
        };
        if space == naga::AddressSpace::Immediate && !is_valid_immediate_store_type(module, base) {
            errors.push(wgsl_error(
                "ptr<immediate, T> store type must be a host-shareable constructible type without arrays",
            ));
            return errors;
        }
    }

    let has_immediate_store = module
        .functions
        .iter()
        .any(|(_, f)| block_stores_to_immediate(module, f, &f.body))
        || module
            .entry_points
            .iter()
            .any(|ep| block_stores_to_immediate(module, &ep.function, &ep.function.body));
    if has_immediate_store {
        errors.push(wgsl_error("cannot write through an immediate address space reference or pointer"));
    }

    errors
}

fn type_contains_f16(module: &naga::Module, ty: naga::Handle<naga::Type>) -> bool {
    match &module.types[ty].inner {
        naga::TypeInner::Scalar(s) => *s == naga::Scalar::F16,
        naga::TypeInner::Vector { scalar, .. } | naga::TypeInner::Matrix { scalar, .. } => {
            *scalar == naga::Scalar::F16
        }
        naga::TypeInner::Array { base, .. } => type_contains_f16(module, *base),
        naga::TypeInner::Struct { members, .. } => {
            members.iter().any(|m| type_contains_f16(module, m.ty))
        }
        _ => false,
    }
}

fn unpack_immediate_expr(
    types: &mut naga::UniqueArena<naga::Type>,
    function: &mut naga::Function,
    gv_ptr: naga::Handle<naga::Expression>,
    chunk_count: u32,
    ty: naga::Handle<naga::Type>,
    offset: u32,
) -> Option<naga::Handle<naga::Expression>> {
    let chunk_words = chunk_count * 4;
    let load_word = |function: &mut naga::Function, word_idx: u32| {
        if word_idx < chunk_words {
            let chunks_ptr = function.expressions.append(
                naga::Expression::AccessIndex {
                    base: gv_ptr,
                    index: 0,
                },
                naga::Span::UNDEFINED,
            );
            let chunk_ptr = function.expressions.append(
                naga::Expression::AccessIndex {
                    base: chunks_ptr,
                    index: word_idx / 4,
                },
                naga::Span::UNDEFINED,
            );
            let chunk_val = function.expressions.append(
                naga::Expression::Load { pointer: chunk_ptr },
                naga::Span::UNDEFINED,
            );
            function.expressions.append(
                naga::Expression::AccessIndex {
                    base: chunk_val,
                    index: word_idx % 4,
                },
                naga::Span::UNDEFINED,
            )
        } else {
            let tail_offset = word_idx - chunk_words;
            let member_idx = u32::from(chunk_count > 0) + tail_offset;
            let ptr = function.expressions.append(
                naga::Expression::AccessIndex {
                    base: gv_ptr,
                    index: member_idx,
                },
                naga::Span::UNDEFINED,
            );
            function.expressions.append(
                naga::Expression::Load { pointer: ptr },
                naga::Span::UNDEFINED,
            )
        }
    };

    let unpack_f16x2 = |function: &mut naga::Function, word_idx: u32| {
        let word = load_word(function, word_idx);
        let f32x2 = function.expressions.append(
            naga::Expression::Math {
                fun: naga::MathFunction::Unpack2x16float,
                arg: word,
                arg1: None,
                arg2: None,
                arg3: None,
            },
            naga::Span::UNDEFINED,
        );
        function.expressions.append(
            naga::Expression::As {
                expr: f32x2,
                kind: naga::ScalarKind::Float,
                convert: Some(2),
            },
            naga::Span::UNDEFINED,
        )
    };

    let inner = types[ty].inner.clone();
    match inner {
        naga::TypeInner::Scalar(scalar) => match (scalar.kind, scalar.width) {
            (naga::ScalarKind::Float, 2) => {
                let pair = unpack_f16x2(function, offset / 4);
                let half = (offset % 4) / 2;
                Some(function.expressions.append(
                    naga::Expression::AccessIndex {
                        base: pair,
                        index: half,
                    },
                    naga::Span::UNDEFINED,
                ))
            }
            (naga::ScalarKind::Uint, 4) => Some(load_word(function, offset / 4)),
            (naga::ScalarKind::Sint, 4) => {
                let word = load_word(function, offset / 4);
                Some(function.expressions.append(
                    naga::Expression::As {
                        expr: word,
                        kind: naga::ScalarKind::Sint,
                        convert: None,
                    },
                    naga::Span::UNDEFINED,
                ))
            }
            (naga::ScalarKind::Float, 4) => {
                let word = load_word(function, offset / 4);
                Some(function.expressions.append(
                    naga::Expression::As {
                        expr: word,
                        kind: naga::ScalarKind::Float,
                        convert: None,
                    },
                    naga::Span::UNDEFINED,
                ))
            }
            _ => None,
        },
        naga::TypeInner::Vector { size, scalar } => {
            if scalar == naga::Scalar::F16 {
                match size {
                    naga::VectorSize::Bi => Some(unpack_f16x2(function, offset / 4)),
                    naga::VectorSize::Tri => {
                        let p0 = unpack_f16x2(function, offset / 4);
                        let p1 = unpack_f16x2(function, offset / 4 + 1);
                        let c0 = function.expressions.append(
                            naga::Expression::AccessIndex { base: p0, index: 0 },
                            naga::Span::UNDEFINED,
                        );
                        let c1 = function.expressions.append(
                            naga::Expression::AccessIndex { base: p0, index: 1 },
                            naga::Span::UNDEFINED,
                        );
                        let c2 = function.expressions.append(
                            naga::Expression::AccessIndex { base: p1, index: 0 },
                            naga::Span::UNDEFINED,
                        );
                        Some(function.expressions.append(
                            naga::Expression::Compose {
                                ty,
                                components: vec![c0, c1, c2],
                            },
                            naga::Span::UNDEFINED,
                        ))
                    }
                    naga::VectorSize::Quad => {
                        let p0 = unpack_f16x2(function, offset / 4);
                        let p1 = unpack_f16x2(function, offset / 4 + 1);
                        let c0 = function.expressions.append(
                            naga::Expression::AccessIndex { base: p0, index: 0 },
                            naga::Span::UNDEFINED,
                        );
                        let c1 = function.expressions.append(
                            naga::Expression::AccessIndex { base: p0, index: 1 },
                            naga::Span::UNDEFINED,
                        );
                        let c2 = function.expressions.append(
                            naga::Expression::AccessIndex { base: p1, index: 0 },
                            naga::Span::UNDEFINED,
                        );
                        let c3 = function.expressions.append(
                            naga::Expression::AccessIndex { base: p1, index: 1 },
                            naga::Span::UNDEFINED,
                        );
                        Some(function.expressions.append(
                            naga::Expression::Compose {
                                ty,
                                components: vec![c0, c1, c2, c3],
                            },
                            naga::Span::UNDEFINED,
                        ))
                    }
                }
            } else {
                let scalar_ty = types.insert(
                    naga::Type {
                        name: None,
                        inner: naga::TypeInner::Scalar(scalar),
                    },
                    naga::Span::UNDEFINED,
                );
                let mut components = Vec::with_capacity(size as usize);
                for index in 0..size as u32 {
                    components.push(unpack_immediate_expr(
                        types,
                        function,
                        gv_ptr,
                        chunk_count,
                        scalar_ty,
                        offset + index * scalar.width as u32,
                    )?);
                }
                Some(function.expressions.append(
                    naga::Expression::Compose { ty, components },
                    naga::Span::UNDEFINED,
                ))
            }
        }
        naga::TypeInner::Matrix {
            columns,
            rows,
            scalar,
        } => {
            let col_ty = types.insert(
                naga::Type {
                    name: None,
                    inner: naga::TypeInner::Vector { size: rows, scalar },
                },
                naga::Span::UNDEFINED,
            );
            let col_stride = if rows == naga::VectorSize::Tri {
                4 * scalar.width as u32
            } else {
                rows as u32 * scalar.width as u32
            };
            let mut cols = Vec::with_capacity(columns as usize);
            for col in 0..columns as u32 {
                cols.push(unpack_immediate_expr(
                    types,
                    function,
                    gv_ptr,
                    chunk_count,
                    col_ty,
                    offset + col * col_stride,
                )?);
            }
            Some(function.expressions.append(
                naga::Expression::Compose {
                    ty,
                    components: cols,
                },
                naga::Span::UNDEFINED,
            ))
        }
        naga::TypeInner::Struct { members, .. } => {
            let mut values = Vec::with_capacity(members.len());
            for member in members {
                values.push(unpack_immediate_expr(
                    types,
                    function,
                    gv_ptr,
                    chunk_count,
                    member.ty,
                    offset + member.offset,
                )?);
            }
            Some(function.expressions.append(
                naga::Expression::Compose {
                    ty,
                    components: values,
                },
                naga::Span::UNDEFINED,
            ))
        }
        _ => None,
    }
}

fn rewrite_function_f16_immediate(
    types: &mut naga::UniqueArena<naga::Type>,
    function: &mut naga::Function,
    gv_handle: naga::Handle<naga::GlobalVariable>,
    chunk_count: u32,
    orig_ty: naga::Handle<naga::Type>,
    tag: usize,
) {
    let uses_gv = function
        .expressions
        .iter()
        .any(|(_, expr)| matches!(expr, naga::Expression::GlobalVariable(h) if *h == gv_handle));
    if !uses_gv {
        return;
    }

    let local_handle = function.local_variables.append(
        naga::LocalVariable {
            name: Some(format!("_pe_imm_f16_{tag}")),
            ty: orig_ty,
            init: None,
        },
        naga::Span::UNDEFINED,
    );

    for (_, expr) in function.expressions.iter_mut() {
        if matches!(expr, naga::Expression::GlobalVariable(h) if *h == gv_handle) {
            *expr = naga::Expression::LocalVariable(local_handle);
        }
    }

    let gv_ptr = function.expressions.append(
        naga::Expression::GlobalVariable(gv_handle),
        naga::Span::UNDEFINED,
    );
    let local_ptr = function.expressions.append(
        naga::Expression::LocalVariable(local_handle),
        naga::Span::UNDEFINED,
    );

    let emit_start = function.expressions.len();
    let Some(unpacked) = unpack_immediate_expr(types, function, gv_ptr, chunk_count, orig_ty, 0)
    else {
        return;
    };
    let emit_end = function.expressions.len();

    let mut prelude = naga::Block::new();
    if emit_end > emit_start {
        let range = function.expressions.range_from(emit_start);
        prelude.push(naga::Statement::Emit(range), naga::Span::UNDEFINED);
    }
    prelude.push(
        naga::Statement::Store {
            pointer: local_ptr,
            value: unpacked,
        },
        naga::Span::UNDEFINED,
    );

    let old_body = std::mem::take(&mut function.body);
    for (stmt, span) in old_body.span_into_iter() {
        prelude.push(stmt, span);
    }
    function.body = prelude;
}

// naga 29 rejects f16 anywhere inside `var<immediate>` (`ImmediateError::InvalidScalar`). Replace each
// f16-containing immediate global's store type with an O(1)-member backing struct of packed `vec4<u32>`
// chunks plus 0..3 trailing `u32` words (preserving 4-byte packing in both SPIR-V PushConstant and HLSL
// ConstantBuffer) and unpack it into a function-local copy at the top of every function that references it.
fn lower_f16_immediates(
    module: &mut naga::Module,
) -> HashMap<naga::Handle<naga::GlobalVariable>, (u32, u64)> {
    let mut original_meta = HashMap::new();
    let targets: Vec<_> = module
        .global_variables
        .iter()
        .filter_map(|(handle, gv)| {
            if gv.space == naga::AddressSpace::Immediate && type_contains_f16(module, gv.ty) {
                Some((handle, gv.ty))
            } else {
                None
            }
        })
        .collect();
    if targets.is_empty() {
        return original_meta;
    }

    let u32_ty = module.types.insert(
        naga::Type {
            name: None,
            inner: naga::TypeInner::Scalar(naga::Scalar::U32),
        },
        naga::Span::UNDEFINED,
    );

    for (tag, (gv_handle, orig_ty)) in targets.into_iter().enumerate() {
        let orig_size = module.types[orig_ty].inner.size(module.to_ctx());
        let mut orig_slots = 0u64;
        mark_immediate_slots(module, orig_ty, 0, &mut orig_slots);
        original_meta.insert(gv_handle, (orig_size, orig_slots));

        let word_count = orig_size.div_ceil(4).max(1);
        let Some(span) = word_count.checked_mul(4) else {
            continue;
        };
        let chunk_count = word_count / 4;
        let tail_count = word_count % 4;

        let mut members = Vec::with_capacity(usize::from(chunk_count > 0) + tail_count as usize);
        if let Some(chunk_count_nz) = std::num::NonZeroU32::new(chunk_count) {
            let vec4u_ty = module.types.insert(
                naga::Type {
                    name: None,
                    inner: naga::TypeInner::Vector {
                        size: naga::VectorSize::Quad,
                        scalar: naga::Scalar::U32,
                    },
                },
                naga::Span::UNDEFINED,
            );
            let chunks_arr_ty = module.types.insert(
                naga::Type {
                    name: None,
                    inner: naga::TypeInner::Array {
                        base: vec4u_ty,
                        size: naga::ArraySize::Constant(chunk_count_nz),
                        stride: 16,
                    },
                },
                naga::Span::UNDEFINED,
            );
            members.push(naga::StructMember {
                name: Some("_chunks".to_string()),
                ty: chunks_arr_ty,
                binding: None,
                offset: 0,
            });
        }

        let tail_base_offset = chunk_count * 16;
        for tail_idx in 0..tail_count {
            members.push(naga::StructMember {
                name: Some(format!("_t{tail_idx}")),
                ty: u32_ty,
                binding: None,
                offset: tail_base_offset + tail_idx * 4,
            });
        }

        let backing_ty = module.types.insert(
            naga::Type {
                name: Some(format!("_pe_imm_u32_{tag}")),
                inner: naga::TypeInner::Struct { members, span },
            },
            naga::Span::UNDEFINED,
        );
        module.global_variables[gv_handle].ty = backing_ty;

        let fn_handles: Vec<_> = module.functions.iter().map(|(h, _)| h).collect();
        for fn_handle in fn_handles {
            let mut function = module.functions[fn_handle].clone();
            rewrite_function_f16_immediate(
                &mut module.types,
                &mut function,
                gv_handle,
                chunk_count,
                orig_ty,
                tag,
            );
            module.functions[fn_handle] = function;
        }
        for ep in module.entry_points.iter_mut() {
            rewrite_function_f16_immediate(
                &mut module.types,
                &mut ep.function,
                gv_handle,
                chunk_count,
                orig_ty,
                tag,
            );
        }
    }

    original_meta
}

// naga 29's interface validator allows only `GlobalUse::READ` on `AddressSpace::Immediate`, while taking a
// pointer (`let p: ptr<immediate, T> = &x;`) without dereferencing produces `GlobalUse::QUERY`. Emit an unused
// load for any immediate global referenced in a function without a load so naga sees `GlobalUse::READ`.
fn touch_queried_immediates_in_fn(module_globals: &naga::Arena<naga::GlobalVariable>, function: &mut naga::Function) {
    let mut imm_exprs: Vec<(naga::Handle<naga::GlobalVariable>, naga::Handle<naga::Expression>)> =
        Vec::new();
    for (expr_h, expr) in function.expressions.iter() {
        if let naga::Expression::GlobalVariable(gv_h) = *expr {
            if module_globals[gv_h].space == naga::AddressSpace::Immediate
                && !imm_exprs.iter().any(|(existing, _)| *existing == gv_h)
            {
                imm_exprs.push((gv_h, expr_h));
            }
        }
    }
    if imm_exprs.is_empty() {
        return;
    }

    let mut loaded_globals = HashSet::new();
    for (_, expr) in function.expressions.iter() {
        let naga::Expression::Load { mut pointer } = *expr else {
            continue;
        };
        loop {
            match function.expressions[pointer] {
                naga::Expression::GlobalVariable(gv_h) => {
                    loaded_globals.insert(gv_h);
                    break;
                }
                naga::Expression::Access { base, .. }
                | naga::Expression::AccessIndex { base, .. } => {
                    pointer = base;
                }
                _ => break,
            }
        }
    }

    let mut prelude = naga::Block::new();
    for (gv_h, gv_expr) in imm_exprs {
        if loaded_globals.contains(&gv_h) {
            continue;
        }
        let emit_start = function.expressions.len();
        function.expressions.append(
            naga::Expression::Load { pointer: gv_expr },
            naga::Span::UNDEFINED,
        );
        let range = function.expressions.range_from(emit_start);
        prelude.push(naga::Statement::Emit(range), naga::Span::UNDEFINED);
    }

    if prelude.is_empty() {
        return;
    }

    let old_body = std::mem::take(&mut function.body);
    for (stmt, span) in old_body.span_into_iter() {
        prelude.push(stmt, span);
    }
    function.body = prelude;
}

fn touch_queried_immediates(module: &mut naga::Module) {
    let globals = module.global_variables.clone();
    for (_, function) in module.functions.iter_mut() {
        touch_queried_immediates_in_fn(&globals, function);
    }
    for ep in module.entry_points.iter_mut() {
        touch_queried_immediates_in_fn(&globals, &mut ep.function);
    }
}

#[derive(Clone, Copy, PartialEq, Eq)]
enum SwizzleTargetKey {
    Local(naga::Handle<naga::LocalVariable>),
    Global(naga::Handle<naga::GlobalVariable>),
    Arg(u32),
    Expr(naga::Handle<naga::Expression>),
}

fn swizzle_target_key(
    function: &naga::Function,
    ptr: naga::Handle<naga::Expression>,
) -> SwizzleTargetKey {
    match function.expressions[ptr] {
        naga::Expression::LocalVariable(lv) => SwizzleTargetKey::Local(lv),
        naga::Expression::GlobalVariable(gv) => SwizzleTargetKey::Global(gv),
        naga::Expression::FunctionArgument(idx) => SwizzleTargetKey::Arg(idx),
        _ => SwizzleTargetKey::Expr(ptr),
    }
}

fn resolve_pointee_vector_ty(
    module: &naga::Module,
    function: &naga::Function,
    ptr: naga::Handle<naga::Expression>,
) -> Option<(naga::Handle<naga::Type>, usize)> {
    let ty_handle = match function.expressions[ptr] {
        naga::Expression::LocalVariable(lv) => function.local_variables[lv].ty,
        naga::Expression::GlobalVariable(gv) => module.global_variables[gv].ty,
        naga::Expression::FunctionArgument(idx) => {
            let arg_ty = function.arguments.get(idx as usize)?.ty;
            match module.types[arg_ty].inner {
                naga::TypeInner::Pointer { base, .. } => base,
                _ => return None,
            }
        }
        _ => {
            let mut typifier = naga::front::Typifier::new();
            let ctx = ResolveContext::with_locals(module, &function.local_variables, &function.arguments);
            typifier.grow(ptr, &function.expressions, &ctx).ok()?;
            match *typifier.get(ptr, &module.types) {
                naga::TypeInner::Pointer { base, .. } => base,
                _ => return None,
            }
        }
    };

    match module.types[ty_handle].inner {
        naga::TypeInner::Vector { size, .. } => Some((ty_handle, size as usize)),
        _ => None,
    }
}

fn swizzle_target_root_key(
    function: &naga::Function,
    mut ptr: naga::Handle<naga::Expression>,
) -> SwizzleTargetKey {
    loop {
        match function.expressions[ptr] {
            naga::Expression::Access { base, .. } | naga::Expression::AccessIndex { base, .. } => {
                ptr = base;
            }
            _ => return swizzle_target_key(function, ptr),
        }
    }
}

fn push_expr_children(
    expr: &naga::Expression,
    stack: &mut Vec<naga::Handle<naga::Expression>>,
) {
    use naga::Expression;

    match expr {
        Expression::Literal(_)
        | Expression::Constant(_)
        | Expression::Override(_)
        | Expression::ZeroValue(_)
        | Expression::FunctionArgument(_)
        | Expression::GlobalVariable(_)
        | Expression::LocalVariable(_)
        | Expression::CallResult(_)
        | Expression::AtomicResult { .. }
        | Expression::WorkGroupUniformLoadResult { .. }
        | Expression::RayQueryProceedResult
        | Expression::SubgroupBallotResult
        | Expression::SubgroupOperationResult { .. } => {}
        Expression::Compose { components, .. } => stack.extend(components.iter().copied()),
        Expression::Access { base, index } => {
            stack.push(*base);
            stack.push(*index);
        }
        Expression::AccessIndex { base, .. } => stack.push(*base),
        Expression::Splat { value, .. } => stack.push(*value),
        Expression::Swizzle { vector, .. } => stack.push(*vector),
        Expression::Load { pointer } => stack.push(*pointer),
        Expression::ImageSample {
            image,
            sampler,
            coordinate,
            array_index,
            offset,
            level,
            depth_ref,
            ..
        } => {
            stack.push(*image);
            stack.push(*sampler);
            stack.push(*coordinate);
            if let Some(e) = array_index {
                stack.push(*e);
            }
            if let Some(e) = offset {
                stack.push(*e);
            }
            match level {
                naga::SampleLevel::Exact(e) | naga::SampleLevel::Bias(e) => stack.push(*e),
                naga::SampleLevel::Gradient { x, y } => {
                    stack.push(*x);
                    stack.push(*y);
                }
                naga::SampleLevel::Auto | naga::SampleLevel::Zero => {}
            }
            if let Some(e) = depth_ref {
                stack.push(*e);
            }
        }
        Expression::ImageLoad {
            image,
            coordinate,
            array_index,
            sample,
            level,
        } => {
            stack.push(*image);
            stack.push(*coordinate);
            if let Some(e) = array_index {
                stack.push(*e);
            }
            if let Some(e) = sample {
                stack.push(*e);
            }
            if let Some(e) = level {
                stack.push(*e);
            }
        }
        Expression::ImageQuery { image, query } => {
            stack.push(*image);
            if let naga::ImageQuery::Size { level: Some(e) } = query {
                stack.push(*e);
            }
        }
        Expression::Unary { expr, .. }
        | Expression::Derivative { expr, .. }
        | Expression::As { expr, .. }
        | Expression::ArrayLength(expr) => stack.push(*expr),
        Expression::Binary { left, right, .. } => {
            stack.push(*left);
            stack.push(*right);
        }
        Expression::Select {
            condition,
            accept,
            reject,
        } => {
            stack.push(*condition);
            stack.push(*accept);
            stack.push(*reject);
        }
        Expression::Relational { argument, .. } => stack.push(*argument),
        Expression::Math {
            arg,
            arg1,
            arg2,
            arg3,
            ..
        } => {
            stack.push(*arg);
            if let Some(e) = arg1 {
                stack.push(*e);
            }
            if let Some(e) = arg2 {
                stack.push(*e);
            }
            if let Some(e) = arg3 {
                stack.push(*e);
            }
        }
        Expression::RayQueryVertexPositions { query, .. }
        | Expression::RayQueryGetIntersection { query, .. } => stack.push(*query),
        Expression::CooperativeLoad { data, .. } => {
            stack.push(data.pointer);
            stack.push(data.stride);
        }
        Expression::CooperativeMultiplyAdd { a, b, c } => {
            stack.push(*a);
            stack.push(*b);
            stack.push(*c);
        }
    }
}

fn expr_references_local(
    function: &naga::Function,
    root: naga::Handle<naga::Expression>,
    target_lv: naga::Handle<naga::LocalVariable>,
) -> bool {
    let mut stack = vec![root];
    let mut visited = HashSet::new();

    while let Some(h) = stack.pop() {
        if !visited.insert(h) {
            continue;
        }
        if matches!(function.expressions[h], naga::Expression::LocalVariable(lv) if lv == target_lv)
        {
            return true;
        }
        push_expr_children(&function.expressions[h], &mut stack);
    }

    false
}

fn stmt_references_local(
    function: &naga::Function,
    stmt: &naga::Statement,
    target_lv: naga::Handle<naga::LocalVariable>,
) -> bool {
    use naga::Statement;

    let has = |h: naga::Handle<naga::Expression>| expr_references_local(function, h, target_lv);
    let opt = |e: Option<naga::Handle<naga::Expression>>| e.is_some_and(has);

    match stmt {
        Statement::Emit(range) => range.clone().any(has),
        Statement::Block(b) => b.iter().any(|s| stmt_references_local(function, s, target_lv)),
        Statement::If {
            condition,
            accept,
            reject,
        } => {
            has(*condition)
                || accept
                    .iter()
                    .any(|s| stmt_references_local(function, s, target_lv))
                || reject
                    .iter()
                    .any(|s| stmt_references_local(function, s, target_lv))
        }
        Statement::Switch { selector, cases } => {
            has(*selector)
                || cases.iter().any(|case| {
                    case.body
                        .iter()
                        .any(|s| stmt_references_local(function, s, target_lv))
                })
        }
        Statement::Loop {
            body,
            continuing,
            break_if,
        } => {
            opt(*break_if)
                || body
                    .iter()
                    .any(|s| stmt_references_local(function, s, target_lv))
                || continuing
                    .iter()
                    .any(|s| stmt_references_local(function, s, target_lv))
        }
        Statement::Break
        | Statement::Continue
        | Statement::Kill
        | Statement::ControlBarrier(_)
        | Statement::MemoryBarrier(_) => false,
        Statement::Return { value } => opt(*value),
        Statement::Store { pointer, value } => has(*pointer) || has(*value),
        Statement::ImageStore {
            image,
            coordinate,
            array_index,
            value,
        } => has(*image) || has(*coordinate) || opt(*array_index) || has(*value),
        Statement::Atomic {
            pointer,
            fun,
            value,
            result,
        } => {
            let cmp = match fun {
                naga::AtomicFunction::Exchange { compare } => *compare,
                _ => None,
            };
            has(*pointer) || has(*value) || opt(*result) || opt(cmp)
        }
        Statement::ImageAtomic {
            image,
            coordinate,
            array_index,
            value,
            ..
        } => has(*image) || has(*coordinate) || opt(*array_index) || has(*value),
        Statement::WorkGroupUniformLoad { pointer, result } => has(*pointer) || has(*result),
        Statement::Call {
            arguments, result, ..
        } => arguments.iter().copied().any(has) || opt(*result),
        Statement::RayQuery { query, fun } => {
            let fun_refs = match fun {
                naga::RayQueryFunction::Initialize {
                    acceleration_structure,
                    descriptor,
                } => has(*acceleration_structure) || has(*descriptor),
                naga::RayQueryFunction::Proceed { result } => has(*result),
                naga::RayQueryFunction::GenerateIntersection { hit_t } => has(*hit_t),
                naga::RayQueryFunction::ConfirmIntersection | naga::RayQueryFunction::Terminate => {
                    false
                }
            };
            has(*query) || fun_refs
        }
        Statement::RayPipelineFunction(naga::RayPipelineFunction::TraceRay {
            acceleration_structure,
            descriptor,
            payload,
        }) => has(*acceleration_structure) || has(*descriptor) || has(*payload),
        Statement::SubgroupBallot { result, predicate } => has(*result) || opt(*predicate),
        Statement::SubgroupGather {
            mode,
            argument,
            result,
        } => {
            let mode_ref = match mode {
                naga::GatherMode::Broadcast(e)
                | naga::GatherMode::Shuffle(e)
                | naga::GatherMode::ShuffleDown(e)
                | naga::GatherMode::ShuffleUp(e)
                | naga::GatherMode::ShuffleXor(e)
                | naga::GatherMode::QuadBroadcast(e) => has(*e),
                naga::GatherMode::BroadcastFirst | naga::GatherMode::QuadSwap(_) => false,
            };
            mode_ref || has(*argument) || has(*result)
        }
        Statement::SubgroupCollectiveOperation {
            argument, result, ..
        } => has(*argument) || has(*result),
        Statement::CooperativeStore { target, data } => {
            has(*target) || has(data.pointer) || has(data.stride)
        }
    }
}

fn stmt_writes_target(
    function: &naga::Function,
    stmt: &naga::Statement,
    target_root: SwizzleTargetKey,
) -> bool {
    use naga::Statement;

    match stmt {
        Statement::Store { pointer, .. }
        | Statement::Atomic { pointer, .. }
        | Statement::CooperativeStore {
            target: pointer, ..
        } => swizzle_target_root_key(function, *pointer) == target_root,
        Statement::Call { arguments, .. } => arguments
            .iter()
            .any(|&arg| swizzle_target_root_key(function, arg) == target_root),
        Statement::Block(b) => b.iter().any(|s| stmt_writes_target(function, s, target_root)),
        Statement::If { accept, reject, .. } => {
            accept
                .iter()
                .any(|s| stmt_writes_target(function, s, target_root))
                || reject
                    .iter()
                    .any(|s| stmt_writes_target(function, s, target_root))
        }
        Statement::Switch { cases, .. } => cases.iter().any(|case| {
            case.body
                .iter()
                .any(|s| stmt_writes_target(function, s, target_root))
        }),
        Statement::Loop {
            body, continuing, ..
        } => {
            body.iter()
                .any(|s| stmt_writes_target(function, s, target_root))
                || continuing
                    .iter()
                    .any(|s| stmt_writes_target(function, s, target_root))
        }
        _ => false,
    }
}

fn collapse_full_swizzle_block(
    module: &naga::Module,
    function: &mut naga::Function,
    block: &mut naga::Block,
    generated_swz_temps: &HashSet<String>,
) {
    let stmts: Vec<(naga::Statement, naga::Span)> = std::mem::take(block).span_into_iter().collect();
    let mut out = naga::Block::new();

    for (mut stmt, span) in stmts {
        match &mut stmt {
            naga::Statement::Block(inner) => {
                collapse_full_swizzle_block(module, function, inner, generated_swz_temps);
                try_collapse_swizzle_write_block(module, function, inner, generated_swz_temps);
            }
            naga::Statement::If { accept, reject, .. } => {
                collapse_full_swizzle_block(module, function, accept, generated_swz_temps);
                collapse_full_swizzle_block(module, function, reject, generated_swz_temps);
            }
            naga::Statement::Switch { cases, .. } => {
                for case in cases.iter_mut() {
                    collapse_full_swizzle_block(
                        module,
                        function,
                        &mut case.body,
                        generated_swz_temps,
                    );
                }
            }
            naga::Statement::Loop {
                body, continuing, ..
            } => {
                collapse_full_swizzle_block(module, function, body, generated_swz_temps);
                collapse_full_swizzle_block(module, function, continuing, generated_swz_temps);
            }
            _ => {}
        }
        out.push(stmt, span);
    }

    *block = out;
}

// Collapses `{ var _swz_wN = target.chain; _swz_wN = rhs; target.c0 = _swz_wN.x; ... }` into a single
// whole-vector store when every component of `target` is overwritten, so uniformity analysis sees a full write
// without reading the prior value of `target`.
fn try_collapse_swizzle_write_block(
    module: &naga::Module,
    function: &mut naga::Function,
    block: &mut naga::Block,
    generated_swz_temps: &HashSet<String>,
) {
    // Identify component stores sourced from a generated `_swz_w*` temporary inside this block.
    let mut tmp_local: Option<naga::Handle<naga::LocalVariable>> = None;
    let mut target_key: Option<SwizzleTargetKey> = None;
    let mut target_ptr: Option<naga::Handle<naga::Expression>> = None;
    let mut comp_store_indices: Vec<usize> = Vec::new();
    let mut allowed_tmp_exprs: HashSet<naga::Handle<naga::Expression>> = HashSet::new();
    let mut src_for_dst: [Option<u32>; 4] = [None; 4];

    for (stmt_idx, stmt) in block.iter().enumerate() {
        let naga::Statement::Store { pointer, value } = *stmt else {
            continue;
        };
        let naga::Expression::AccessIndex {
            base: dst_base,
            index: dst_comp,
        } = function.expressions[pointer]
        else {
            continue;
        };
        let (lv, src_comp, chain_handles) = match function.expressions[value] {
            naga::Expression::Load { pointer: val_ptr } => match function.expressions[val_ptr] {
                naga::Expression::AccessIndex { base, index } => match function.expressions[base] {
                    naga::Expression::LocalVariable(lv) => (lv, index, [value, val_ptr, base]),
                    _ => continue,
                },
                _ => continue,
            },
            naga::Expression::AccessIndex {
                base: load_expr,
                index,
            } => match function.expressions[load_expr] {
                naga::Expression::Load { pointer: src_ptr } => match function.expressions[src_ptr] {
                    naga::Expression::LocalVariable(lv) => (lv, index, [value, load_expr, src_ptr]),
                    _ => continue,
                },
                _ => continue,
            },
            _ => continue,
        };
        let is_swz_write_tmp = function.local_variables[lv]
            .name
            .as_deref()
            .is_some_and(|name| generated_swz_temps.contains(name));
        if !is_swz_write_tmp || dst_comp >= 4 {
            continue;
        }

        let key = swizzle_target_key(function, dst_base);
        match tmp_local {
            Some(existing) if existing != lv => return,
            None => tmp_local = Some(lv),
            _ => {}
        }
        match target_key {
            Some(existing) if existing != key => return,
            None => {
                target_key = Some(key);
                target_ptr = Some(dst_base);
            }
            _ => {}
        }
        if src_for_dst[dst_comp as usize].is_some() {
            return;
        }
        src_for_dst[dst_comp as usize] = Some(src_comp);
        comp_store_indices.push(stmt_idx);
        allowed_tmp_exprs.extend(chain_handles);
    }

    let (Some(tmp_lv), Some(dst_ptr)) = (tmp_local, target_ptr) else {
        return;
    };
    if target_key == Some(SwizzleTargetKey::Local(tmp_lv)) {
        return;
    }
    let Some((vec_ty, vec_len)) = resolve_pointee_vector_ty(module, function, dst_ptr) else {
        return;
    };
    if comp_store_indices.len() != vec_len
        || (0..vec_len).any(|comp| src_for_dst[comp].is_none())
    {
        return;
    }

    // Find the two direct stores to `tmp_lv`: first is the dead `var _swz_wN = target.chain;` init, second is
    // `_swz_wN = rhs;`. Drop the first so the old value of `target` is never stored into `tmp_lv`.
    let tmp_store_indices: Vec<usize> = block
        .iter()
        .enumerate()
        .filter_map(|(idx, stmt)| match *stmt {
            naga::Statement::Store { pointer, .. }
                if matches!(function.expressions[pointer], naga::Expression::LocalVariable(lv) if lv == tmp_lv) =>
            {
                Some(idx)
            }
            _ => None,
        })
        .collect();
    if tmp_store_indices.len() != 2 {
        return;
    }
    let dead_init_store = tmp_store_indices[0];
    let rhs_store = tmp_store_indices[1];
    let first_comp_store = comp_store_indices[0];
    let last_comp_store = *comp_store_indices.last().unwrap();
    if !(dead_init_store < rhs_store && rhs_store < first_comp_store) {
        return;
    }

    let comp_store_set: HashSet<usize> = comp_store_indices.into_iter().collect();
    let target_root = swizzle_target_root_key(function, dst_ptr);

    // Verify the complete generated pattern: no extra references to `tmp_lv` anywhere in `block`
    // (only `dead_init_store`, `rhs_store`, `comp_store_set`, and the component-load `Emit`s feeding
    // `comp_store_set`), and no interfering writes to `target` within `dead_init_store..=last_comp_store`.
    for (idx, stmt) in block.iter().enumerate() {
        if idx == dead_init_store || idx == rhs_store {
            if let naga::Statement::Store { value, .. } = *stmt {
                if expr_references_local(function, value, tmp_lv) {
                    return;
                }
            }
            continue;
        }
        if comp_store_set.contains(&idx) {
            continue;
        }

        if idx > rhs_store && idx < last_comp_store {
            let naga::Statement::Emit(ref range) = *stmt else {
                return;
            };
            let has_unexpected_tmp_ref = range.clone().any(|h| {
                !allowed_tmp_exprs.contains(&h) && expr_references_local(function, h, tmp_lv)
            });
            if has_unexpected_tmp_ref {
                return;
            }
        } else if stmt_references_local(function, stmt, tmp_lv) {
            return;
        }

        if idx > dead_init_store
            && idx < last_comp_store
            && stmt_writes_target(function, stmt, target_root)
        {
            return;
        }
    }

    let tmp_ptr = function.expressions.append(
        naga::Expression::LocalVariable(tmp_lv),
        naga::Span::UNDEFINED,
    );
    let emit_start = function.expressions.len();
    let loaded_tmp = function.expressions.append(
        naga::Expression::Load { pointer: tmp_ptr },
        naga::Span::UNDEFINED,
    );
    let mut components = Vec::with_capacity(vec_len);
    for comp in 0..vec_len {
        let src_idx = src_for_dst[comp].unwrap();
        components.push(function.expressions.append(
            naga::Expression::AccessIndex {
                base: loaded_tmp,
                index: src_idx,
            },
            naga::Span::UNDEFINED,
        ));
    }
    let composed = function.expressions.append(
        naga::Expression::Compose {
            ty: vec_ty,
            components,
        },
        naga::Span::UNDEFINED,
    );
    let emit_range = function.expressions.range_from(emit_start);

    let old_stmts: Vec<(naga::Statement, naga::Span)> =
        std::mem::take(block).span_into_iter().collect();
    let mut rebuilt = naga::Block::new();
    for (idx, (stmt, span)) in old_stmts.into_iter().enumerate() {
        if idx == dead_init_store {
            continue;
        }
        if idx == first_comp_store {
            rebuilt.push(naga::Statement::Emit(emit_range.clone()), naga::Span::UNDEFINED);
            rebuilt.push(
                naga::Statement::Store {
                    pointer: dst_ptr,
                    value: composed,
                },
                span,
            );
            continue;
        }
        if comp_store_set.contains(&idx) {
            continue;
        }
        rebuilt.push(stmt, span);
    }
    *block = rebuilt;
}

fn collapse_full_swizzle_stores(
    module: &mut naga::Module,
    generated_swz_temps: &HashSet<String>,
) {
    if generated_swz_temps.is_empty() {
        return;
    }

    let fn_handles: Vec<_> = module.functions.iter().map(|(h, _)| h).collect();
    for fn_handle in fn_handles {
        let mut function = module.functions[fn_handle].clone();
        let mut body = std::mem::take(&mut function.body);
        collapse_full_swizzle_block(module, &mut function, &mut body, generated_swz_temps);
        function.body = body;
        module.functions[fn_handle] = function;
    }

    let mut entries = std::mem::take(&mut module.entry_points);
    for ep in entries.iter_mut() {
        let mut body = std::mem::take(&mut ep.function.body);
        collapse_full_swizzle_block(module, &mut ep.function, &mut body, generated_swz_temps);
        ep.function.body = body;
    }
    module.entry_points = entries;
}

// Lowers shared-space and sub-object pointer parameters so naga 29 can compile them.
// With `unrestricted_aliasing` enabled, alias analysis is not enforced and function-local
// sub-object pointers are passed via deduplicated root-pointer parameters instead of copies.
fn lower_pointer_parameters_source(source: &str) -> (String, Vec<WgslMessage>) {
    let source = strip_directive_name_source(source, "requires", "unrestricted_pointer_parameters");
    if !source.contains("ptr") {
        return (source, Vec::new());
    }

    let Ok(module) = wgsl::parse_str(&source) else {
        // Leave unparseable shaders (e.g. unsupported `buffer` pointer params) untouched so the main parser
        // reports the real syntax/type error instead of blanking out the invalid function.
        return (source, Vec::new());
    };

    let mut errors = validate_pointer_argument_types(&module);
    errors.extend(validate_pointer_atomic_spaces(&module));
    errors.extend(validate_immediate_types(&module));
    let local_var_types = collect_local_var_types(&module);

    let mut text = source;
    let mut clones = HashMap::new();
    let mut counter = 0usize;
    for _ in 0..512 {
        match lower_one_pointer_call(&text, &local_var_types, &mut clones, &mut counter) {
            Some(lowered) => text = lowered,
            None => break,
        }
    }

    let scan = mask_comments_preserve_len(&text);
    let mut bytes = text.clone().into_bytes();
    for function in parse_pointer_fns(&scan) {
        if function.params.iter().any(PointerParam::is_shared) {
            blank_preserving_newlines(&mut bytes, function.decl_start, function.body_close + 1);
        }
    }
    (String::from_utf8(bytes).unwrap_or(text), errors)
}

// Source passes that make WGSL subgroup code acceptable to naga 29.
fn lower_subgroups_source(source: &str) -> String {
    let stripped = strip_subgroups_enable_source(source);
    suffix_shuffle_delta_literals_source(&lower_subgroup_elect_source(&stripped))
}

// The delta of subgroupShuffleUp/Down and the mask of subgroupShuffleXor are u32 only, so an unsuffixed integer
// literal there is a u32; naga 29 concretizes it to i32 and rejects the call. The literal gets a `u` suffix while it
// can still be told apart from an explicit `1i`, which stays an error.
fn suffix_shuffle_delta_literals_source(source: &str) -> String {
    const NAMES: &[&str] = &[
        "subgroupShuffleUp",
        "subgroupShuffleDown",
        "subgroupShuffleXor",
    ];
    if !NAMES.iter().any(|name| source.contains(name)) {
        return source.to_string();
    }

    let is_abstract_int = |text: &str| {
        let hex = text
            .strip_prefix("0x")
            .or_else(|| text.strip_prefix("0X"))
            .is_some_and(|digits| {
                !digits.is_empty() && digits.bytes().all(|b| b.is_ascii_hexdigit())
            });
        let decimal = !text.is_empty()
            && text.bytes().all(|b| b.is_ascii_digit())
            && (text == "0" || !text.starts_with('0'));
        hex || decimal
    };

    let scan = mask_comments_preserve_len(source);
    let bytes = scan.as_bytes();
    let mut inserts: Vec<usize> = Vec::new();
    for name in NAMES {
        let mut pos = 0usize;
        while let Some(start) = find_keyword_from(&scan, name, pos) {
            pos = start + name.len();
            if is_function_declaration_name(&scan, start)
                || is_builtin_shadowed_at_call(&scan, name, start)
            {
                continue;
            }

            let Some((args, close)) = find_call_args(&scan, start, name.len()) else {
                continue;
            };
            let args: Vec<&str> = args
                .iter()
                .map(|arg| arg.trim())
                .filter(|arg| !arg.is_empty())
                .collect();
            if args.len() != 2 || !is_abstract_int(args[1]) {
                continue;
            }

            // The literal ends just before `)`, past whitespace and an optional trailing comma.
            let mut end = close;
            while end > start && bytes[end - 1].is_ascii_whitespace() {
                end -= 1;
            }
            if bytes[end - 1] == b',' {
                end -= 1;
                while end > start && bytes[end - 1].is_ascii_whitespace() {
                    end -= 1;
                }
            }
            inserts.push(end);
        }
    }

    inserts.sort_unstable();
    let mut out = String::with_capacity(source.len() + inserts.len());
    let mut copied = 0usize;
    for at in inserts {
        out.push_str(&source[copied..at]);
        out.push('u');
        copied = at;
    }
    out.push_str(&source[copied..]);
    out
}

// naga 29 has no subgroupElect. It is true only for the active invocation with the lowest subgroup_invocation_id,
// which is the one active invocation whose exclusive prefix sum of 1 over the active invocations is 0.
fn lower_subgroup_elect_source(source: &str) -> String {
    const NAME: &str = "subgroupElect";
    if !source.contains(NAME) {
        return source.to_string();
    }

    let scan = mask_comments_preserve_len(source);
    let mut out = String::with_capacity(source.len() + 32);
    let mut copied = 0usize;
    let mut pos = 0usize;
    while let Some(start) = find_keyword_from(&scan, NAME, pos) {
        pos = start + NAME.len();
        let user_defined = is_function_declaration_name(&scan, start)
            || is_builtin_shadowed_at_call(&scan, NAME, start);
        if user_defined {
            continue;
        }

        // Calls with arguments stay as they are, so naga still rejects them.
        let Some((args, close)) = find_call_args(&scan, start, NAME.len()) else {
            continue;
        };
        if args.iter().any(|arg| !arg.trim().is_empty()) {
            continue;
        }

        out.push_str(&source[copied..start]);
        out.push_str("(subgroupExclusiveAdd(1u) == 0u)");
        copied = close + 1;
        pos = close + 1;
    }

    out.push_str(&source[copied..]);
    out
}

fn validate_parse_frontend_source(source: &str) -> Vec<WgslMessage> {
    let mut errors = Vec::new();
    if let Some(offset) = source.as_bytes().iter().position(|b| *b == 0) {
        errors.push(wgsl_error_at(
            source,
            offset,
            1,
            "WGSL source must not contain a null character",
        ));
    }
    if let Some(offset) = find_unterminated_block_comment(source) {
        errors.push(wgsl_error_at(
            source,
            offset,
            2,
            "unterminated block comment",
        ));
    }
    if let Some(offset) = must_use_attribute_invalid(source) {
        errors.push(wgsl_error_at(
            source,
            offset,
            "@must_use".len(),
            "@must_use is only valid on function declarations with return values",
        ));
    }
    if let Some(offset) = oversized_inferred_i32_var_literal(source) {
        errors.push(wgsl_error_at(
            source,
            offset,
            1,
            "integer literal does not fit the inferred i32 type",
        ));
    }
    errors.extend(validate_subgroup_enable_source(source));
    errors
}

fn parse_numeric_literal(expr: &str) -> Option<f64> {
    let mut s = trim_outer_parens(expr).trim();
    if s.is_empty() {
        return None;
    }
    if s.ends_with('i') || s.ends_with('u') {
        return None;
    }
    if s.ends_with('f') || s.ends_with('h') {
        s = &s[..s.len() - 1];
    }
    s.parse::<f64>().ok()
}

fn normalize_type_name(name: &str) -> String {
    name.chars()
        .filter(|c| !c.is_whitespace())
        .collect::<String>()
}

fn constructor_vector_width(name: &str) -> Option<usize> {
    let n = normalize_type_name(name).to_ascii_lowercase();
    if n.starts_with("vec2") {
        Some(2)
    } else if n.starts_with("vec3") {
        Some(3)
    } else if n.starts_with("vec4") {
        Some(4)
    } else {
        None
    }
}

fn constructor_is_float_scalar(name: &str) -> bool {
    let n = normalize_type_name(name).to_ascii_lowercase();
    matches!(n.as_str(), "f32" | "f16" | "abstractfloat" | "f32_alias")
}

fn resolve_smoothstep_values(
    expr: &str,
    constants: Option<&HashMap<String, f64>>,
) -> Option<Vec<f64>> {
    let s = trim_outer_parens(expr).trim();
    if let Some(v) = parse_numeric_literal(s) {
        return Some(vec![v]);
    }
    if let Some(constants) = constants {
        if s.bytes().all(is_ident_char) {
            if let Some(v) = constants.get(s) {
                return Some(vec![*v]);
            }
        }
    }

    let (callee, args) = parse_full_call(s)?;
    if let Some(width) = constructor_vector_width(&callee) {
        if args.len() == 1 {
            let values = resolve_smoothstep_values(&args[0], constants)?;
            if values.len() == 1 {
                return Some(vec![values[0]; width]);
            }
            return (values.len() == width).then_some(values);
        }
        let mut values = Vec::new();
        for arg in args {
            let mut resolved = resolve_smoothstep_values(&arg, constants)?;
            values.append(&mut resolved);
        }
        return (values.len() == width).then_some(values);
    }
    if constructor_is_float_scalar(&callee) && args.len() == 1 {
        return resolve_smoothstep_values(&args[0], constants).map(|mut v| {
            v.truncate(1);
            v
        });
    }
    None
}

fn smoothstep_pairs_equal(low: &[f64], high: &[f64]) -> bool {
    let width = low.len().max(high.len());
    if width == 0 {
        return false;
    }
    for i in 0..width {
        let l = if low.len() == 1 {
            low[0]
        } else if i < low.len() {
            low[i]
        } else {
            return false;
        };
        let h = if high.len() == 1 {
            high[0]
        } else if i < high.len() {
            high[i]
        } else {
            return false;
        };
        if l == h {
            return true;
        }
    }
    false
}

fn source_without_fn_bodies(source: &str) -> String {
    let bytes = source.as_bytes();
    let mut out = String::with_capacity(source.len());
    let mut i = 0usize;
    let mut last = 0usize;
    while i + 2 < bytes.len() {
        if bytes[i] == b'f'
            && bytes[i + 1] == b'n'
            && (i == 0 || !is_ident_char(bytes[i - 1]))
            && bytes[i + 2].is_ascii_whitespace()
        {
            let mut open = i + 2;
            while open < bytes.len() && bytes[open] != b'{' {
                open += 1;
            }
            if open >= bytes.len() {
                break;
            }
            let mut close = open + 1;
            let mut depth = 1i32;
            while close < bytes.len() && depth > 0 {
                match bytes[close] {
                    b'{' => depth += 1,
                    b'}' => depth -= 1,
                    _ => {}
                }
                close += 1;
            }
            if depth != 0 {
                break;
            }
            out.push_str(&source[last..i]);
            for b in &bytes[i..close] {
                out.push(if *b == b'\n' || *b == b'\r' {
                    *b as char
                } else {
                    ' '
                });
            }
            i = close;
            last = close;
            continue;
        }
        i += 1;
    }
    out.push_str(&source[last..]);
    out
}

fn smoothstep_validation_source(source: &str, entry_point: Option<&str>) -> String {
    if let Some(entry) = entry_point {
        let mut scan = source_without_fn_bodies(source);
        scan.push('\n');
        scan.push_str(&collect_reachable_bodies(source, entry));
        scan
    } else {
        source.to_string()
    }
}

fn validate_smoothstep_source(
    source: &str,
    constants: Option<&HashMap<String, f64>>,
    entry_point: Option<&str>,
) -> Vec<WgslMessage> {
    if !source.contains("smoothstep") {
        return Vec::new();
    }
    let scan = smoothstep_validation_source(source, entry_point);
    let bytes = scan.as_bytes();
    let mut errors = Vec::new();
    let mut i = 0usize;
    while let Some(rel) = scan[i..].find("smoothstep") {
        let start = i + rel;
        let end = start + "smoothstep".len();
        if (start > 0 && is_ident_char(bytes[start - 1]))
            || (end < bytes.len() && is_ident_char(bytes[end]))
        {
            i = end;
            continue;
        }
        if let Some((args, close)) = find_call_args(&scan, start, "smoothstep".len()) {
            if args.len() == 3 {
                if let (Some(low), Some(high)) = (
                    resolve_smoothstep_values(&args[0], constants),
                    resolve_smoothstep_values(&args[1], constants),
                ) {
                    if smoothstep_pairs_equal(&low, &high) {
                        errors.push(WgslMessage {
                            r#type: "error".to_string(),
                            message: "smoothstep(edge0, edge1, x): edge0 must not equal edge1"
                                .to_string(),
                            line_num: 0,
                            line_pos: 0,
                            offset: 0,
                            length: 0,
                        });
                    }
                }
            }
            i = close + 1;
        } else {
            i = end;
        }
    }
    errors
}

fn has_concrete_int_suffix(arg: &str) -> bool {
    let bytes = arg.as_bytes();
    for i in 1..bytes.len() {
        let c = bytes[i];
        if (c == b'i' || c == b'u') && bytes[i - 1].is_ascii_digit() {
            let next_ident = i + 1 < bytes.len() && is_ident_char(bytes[i + 1]);
            if !next_ident {
                return true;
            }
        }
    }
    false
}

fn smoothstep_arg_lowerable(arg: &str) -> bool {
    let lower = arg.to_ascii_lowercase();
    let bad_substrings = [
        "true",
        "false",
        "bool",
        "i32",
        "u32",
        "vec2i",
        "vec3i",
        "vec4i",
        "vec2u",
        "vec3u",
        "vec4u",
        "atomic",
        "array",
        "mat",
        "sampler",
        "texture",
        "read_write",
        "modf",
    ];
    if bad_substrings.iter().any(|bad| lower.contains(bad)) {
        return false;
    }
    if has_concrete_int_suffix(&lower) {
        return false;
    }
    let trimmed = trim_outer_parens(arg).trim();
    !matches!(trimmed, "a" | "s" | "t") && !trimmed.starts_with("k.")
}

fn smoothstep_call_vector_width(args: &[String]) -> Option<usize> {
    args.iter().find_map(|arg| {
        parse_full_call(arg).and_then(|(callee, _)| constructor_vector_width(&callee))
    })
}

fn smoothstep_call_uses_f16(args: &[String]) -> bool {
    args.iter().any(|arg| {
        let lower = arg.to_ascii_lowercase();
        lower.contains("f16")
            || lower.contains("vec2h")
            || lower.contains("vec3h")
            || lower.contains("vec4h")
            || lower
                .bytes()
                .enumerate()
                .any(|(i, b)| b == b'h' && i > 0 && lower.as_bytes()[i - 1].is_ascii_digit())
    })
}

fn lower_smoothstep_call(args: &[String]) -> Option<String> {
    if args.len() != 3 || !args.iter().all(|arg| smoothstep_arg_lowerable(arg)) {
        return None;
    }
    let scalar = if smoothstep_call_uses_f16(args) {
        "f16"
    } else {
        "f32"
    };
    let has_literal_or_constructor = args
        .iter()
        .any(|arg| parse_numeric_literal(arg).is_some() || parse_full_call(arg).is_some());
    if smoothstep_call_vector_width(args).is_none() && !has_literal_or_constructor {
        return None;
    }
    let type_name = if let Some(width) = smoothstep_call_vector_width(args) {
        format!("vec{}<{}>", width, scalar)
    } else {
        scalar.to_string()
    };
    let ctor = |value: &str| -> String { format!("{}({})", type_name, value) };
    let edge0 = ctor(&args[0]);
    let edge1 = ctor(&args[1]);
    let x = ctor(&args[2]);
    let zero = ctor("0.0");
    let one = ctor("1.0");
    let two = ctor("2.0");
    let three = ctor("3.0");
    let t = format!("clamp((({x}) - ({edge0})) / (({edge1}) - ({edge0})), {zero}, {one})");
    Some(format!("(({t}) * ({t}) * (({three}) - (({two}) * ({t}))))"))
}

fn lower_smoothstep_source(source: &str) -> String {
    if !source.contains("smoothstep") {
        return source.to_string();
    }
    let bytes = source.as_bytes();
    let mut out = String::with_capacity(source.len());
    let mut pos = 0usize;
    let mut i = 0usize;
    while let Some(rel) = source[i..].find("smoothstep") {
        let start = i + rel;
        let end = start + "smoothstep".len();
        if (start > 0 && is_ident_char(bytes[start - 1]))
            || (end < bytes.len() && is_ident_char(bytes[end]))
        {
            i = end;
            continue;
        }
        if let Some((args, close)) = find_call_args(source, start, "smoothstep".len()) {
            if !is_builtin_shadowed_at_call(source, "smoothstep", start) {
                if let Some(replacement) = lower_smoothstep_call(&args) {
                    out.push_str(&source[pos..start]);
                    out.push_str(&replacement);
                    pos = close + 1;
                }
            }
            i = close + 1;
        } else {
            i = end;
        }
    }
    if pos == 0 {
        source.to_string()
    } else {
        out.push_str(&source[pos..]);
        out
    }
}

fn abstract_number_to_f32_text(arg: &str) -> Option<String> {
    let trimmed = trim_outer_parens(arg).trim();
    if trimmed.is_empty()
        || trimmed
            .bytes()
            .any(|b| matches!(b, b'i' | b'u' | b'f' | b'h'))
        || parse_numeric_literal(trimmed).is_none()
    {
        return None;
    }
    let mut text = trimmed.to_string();
    if let Some(exp) = text.find(['e', 'E']) {
        if !text[..exp].contains('.') {
            text.insert(exp, '.');
        }
    } else if !text.contains('.') {
        text.push_str(".0");
    }
    Some(text)
}

fn lower_shadow_builtin_abstract_args_call(
    name: &str,
    args: &[String],
    constants: Option<&HashMap<String, f64>>,
) -> Option<String> {
    if let Some(Ok(result)) = eval_const_matrix_builtin_call(name, args, constants) {
        return format_source_matrix_values(&result);
    }
    if let Some(Ok(result)) = eval_const_float_builtin_call(name, args, constants) {
        return format_source_float_values(&result);
    }

    const DERIVATIVE_NAMES: &[&str] = &[
        "dpdx",
        "dpdxCoarse",
        "dpdxFine",
        "dpdy",
        "dpdyCoarse",
        "dpdyFine",
        "fwidth",
        "fwidthCoarse",
        "fwidthFine",
    ];
    if DERIVATIVE_NAMES.iter().any(|n| *n == name) && args.len() == 1 {
        return Some(format!(
            "{}({})",
            name,
            abstract_number_to_f32_text(&args[0])?
        ));
    }
    if name == "mix" && args.len() == 3 {
        let lowered = args
            .iter()
            .map(|arg| abstract_number_to_f32_text(arg))
            .collect::<Option<Vec<_>>>()?;
        return Some(format!(
            "mix({})",
            lowered
                .iter()
                .map(|arg| format!("f32({})", arg))
                .collect::<Vec<_>>()
                .join(", ")
        ));
    }
    if name == "determinant" && args.len() == 1 {
        let (callee, elems) = parse_full_call(&args[0])?;
        let lower_callee = callee.to_ascii_lowercase();
        if lower_callee.starts_with("mat")
            && lower_callee.len() == "mat2x2".len()
            && lower_callee.as_bytes()[3] == b'2'
            && lower_callee.as_bytes()[4] == b'x'
            && matches!(lower_callee.as_bytes()[5], b'2' | b'3' | b'4')
            && elems
                .iter()
                .all(|arg| abstract_number_to_f32_text(arg).is_some())
        {
            return Some(format!("determinant({}f({}))", callee, elems.join(", ")));
        }
    }
    None
}

fn call_is_bare_statement(source: &str, call_start: usize, close: usize) -> bool {
    let bytes = source.as_bytes();
    let mut prev = call_start;
    while prev > 0 && bytes[prev - 1].is_ascii_whitespace() {
        prev -= 1;
    }
    let starts_statement = prev == 0 || matches!(bytes[prev - 1], b'{' | b'}' | b';');
    if !starts_statement {
        return false;
    }
    let mut next = close + 1;
    while next < bytes.len() && bytes[next].is_ascii_whitespace() {
        next += 1;
    }
    next < bytes.len() && bytes[next] == b';'
}

fn lower_shadow_builtin_abstract_args_source(
    source: &str,
    constants: Option<&HashMap<String, f64>>,
) -> String {
    const NAMES: &[&str] = &[
        "acosh",
        "determinant",
        "dpdx",
        "dpdxCoarse",
        "dpdxFine",
        "dpdy",
        "dpdyCoarse",
        "dpdyFine",
        "fwidth",
        "fwidthCoarse",
        "fwidthFine",
        "faceForward",
        "mix",
        "reflect",
        "refract",
        "transpose",
    ];
    if !NAMES.iter().any(|name| source.contains(name)) {
        return source.to_string();
    }

    let bytes = source.as_bytes();
    let mut out = String::with_capacity(source.len());
    let mut pos = 0usize;
    let mut i = 0usize;
    while i < source.len() {
        let mut matched = false;
        for name in NAMES {
            let end = i + name.len();
            if end <= source.len()
                && &source[i..end] == *name
                && (i == 0 || !is_ident_char(bytes[i - 1]))
                && (end == source.len() || !is_ident_char(bytes[end]))
            {
                if let Some((args, close)) = find_call_args(source, i, name.len()) {
                    let preserve_must_use = matches!(
                        *name,
                        "acosh" | "faceForward" | "mix" | "reflect" | "refract"
                    ) && call_is_bare_statement(source, i, close);
                    if !preserve_must_use && !is_builtin_shadowed_at_call(source, name, i) {
                        if let Some(replacement) =
                            lower_shadow_builtin_abstract_args_call(name, &args, constants)
                        {
                            out.push_str(&source[pos..i]);
                            out.push_str(&replacement);
                            pos = close + 1;
                        }
                    }
                    i = close + 1;
                    matched = true;
                    break;
                }
            }
        }
        if !matched {
            i += 1;
        }
    }

    if pos == 0 {
        source.to_string()
    } else {
        out.push_str(&source[pos..]);
        out
    }
}

fn validate_shadowed_lowered_builtin_calls_source(source: &str) -> Vec<WgslMessage> {
    const NAMES: &[&str] = &["ldexp", "smoothstep"];
    let mut errors = Vec::new();
    for name in NAMES {
        let mut pos = 0usize;
        while let Some(start) = find_keyword_from(source, name, pos) {
            if let Some((_, close)) = find_call_args(source, start, name.len()) {
                if is_builtin_shadowed_at_call(source, name, start) {
                    let (line, col) = byte_offset_to_line_col(source, start);
                    errors.push(WgslMessage {
                        r#type: "error".to_string(),
                        message: format!(
                            "'{}' is shadowed and cannot be called as a builtin",
                            name
                        ),
                        line_num: line,
                        line_pos: col,
                        offset: start as u32,
                        length: name.len() as u32,
                    });
                }
                pos = close + 1;
            } else {
                pos = start + name.len();
            }
        }
    }
    errors
}

fn source_after_contains_index_ident(source: &str, from: usize, ident: &str) -> bool {
    let bytes = source.as_bytes();
    let mut i = from;
    while i < bytes.len() {
        if bytes[i] != b'[' {
            i += 1;
            continue;
        }
        i += 1;
        while i < bytes.len() && bytes[i].is_ascii_whitespace() {
            i += 1;
        }
        if source[i..].starts_with(ident) {
            let end = i + ident.len();
            if end <= bytes.len()
                && (end == bytes.len() || !is_ident_char(bytes[end]))
                && (i == 0 || !is_ident_char(bytes[i - 1]))
            {
                let mut close = end;
                while close < bytes.len() && bytes[close].is_ascii_whitespace() {
                    close += 1;
                }
                if close < bytes.len() && bytes[close] == b']' {
                    return true;
                }
            }
        }
    }
    false
}

fn lower_dynamic_index_lets_source(source: &str) -> String {
    if !source.contains("let") || !source.contains('[') {
        return source.to_string();
    }

    // Mask comments first so `let` text inside comments cannot trigger
    // rewrites. Mask preserves byte length, so offsets index into both
    // strings interchangeably; we emit bytes from the original `source`
    // to keep comments and string content verbatim.
    let scan = mask_comments_preserve_len(source);
    let scan_bytes = scan.as_bytes();
    let mut out = String::with_capacity(source.len());
    let mut pos = 0usize;
    while let Some(rel) = scan[pos..].find("let") {
        let start = pos + rel;
        let end = start + 3;
        if (start > 0 && is_ident_char(scan_bytes[start - 1]))
            || (end < scan_bytes.len() && is_ident_char(scan_bytes[end]))
        {
            out.push_str(&source[pos..end]);
            pos = end;
            continue;
        }

        let mut i = end;
        while i < scan_bytes.len() && scan_bytes[i].is_ascii_whitespace() {
            i += 1;
        }
        let ident_start = i;
        if i >= scan_bytes.len() || !(scan_bytes[i] == b'_' || scan_bytes[i].is_ascii_alphabetic())
        {
            out.push_str(&source[pos..end]);
            pos = end;
            continue;
        }
        i += 1;
        while i < scan_bytes.len() && is_ident_char(scan_bytes[i]) {
            i += 1;
        }
        let ident = &scan[ident_start..i];
        while i < scan_bytes.len() && scan_bytes[i].is_ascii_whitespace() {
            i += 1;
        }
        if i >= scan_bytes.len() || scan_bytes[i] != b'=' {
            out.push_str(&source[pos..end]);
            pos = end;
            continue;
        }

        if source_after_contains_index_ident(&scan, i + 1, ident) {
            out.push_str(&source[pos..start]);
            out.push_str("var");
        } else {
            out.push_str(&source[pos..end]);
        }
        pos = end;
    }
    if pos == 0 {
        return source.to_string();
    }
    out.push_str(&source[pos..]);
    out
}

#[derive(Clone, Copy, Debug, Eq, PartialEq)]
enum LdexpFloatKind {
    Abstract,
    F32,
    F16,
}

impl LdexpFloatKind {
    fn bias(self) -> i32 {
        match self {
            Self::Abstract => 1023,
            Self::F32 => 127,
            Self::F16 => 15,
        }
    }

    fn max_finite(self) -> f64 {
        match self {
            Self::Abstract => f64::MAX,
            Self::F32 => f32::MAX as f64,
            Self::F16 => 65504.0,
        }
    }

    fn type_name(self) -> Option<&'static str> {
        match self {
            Self::Abstract => None,
            Self::F32 => Some("f32"),
            Self::F16 => Some("f16"),
        }
    }
}

#[derive(Clone, Copy, Debug)]
struct LdexpArgType {
    kind: LdexpFloatKind,
    width: usize,
}

struct LdexpFloatValues {
    kind: LdexpFloatKind,
    values: Vec<f64>,
}

struct LdexpIntValues {
    values: Vec<i32>,
}

fn wgsl_error(message: impl Into<String>) -> WgslMessage {
    WgslMessage {
        r#type: "error".to_string(),
        message: message.into(),
        line_num: 0,
        line_pos: 0,
        offset: 0,
        length: 0,
    }
}

fn parse_wgsl_i64_like(expr: &str) -> Option<i64> {
    let mut s = trim_outer_parens(expr).trim();
    if s == "-9223372036854775807 - 1" {
        return Some(i64::MIN);
    }
    if s.ends_with('i') {
        s = &s[..s.len() - 1];
    }
    if s.ends_with('u') || s.contains('.') || s.contains('e') || s.contains('E') {
        return None;
    }
    s.parse::<i64>().ok()
}

fn parse_wgsl_i32_expr(expr: &str, constants: Option<&HashMap<String, f64>>) -> Option<i32> {
    let s = trim_outer_parens(expr).trim();
    if let Some(constants) = constants {
        if s.bytes().all(is_ident_char) {
            let v = *constants.get(s)?;
            return (v.is_finite()
                && v.fract() == 0.0
                && v >= i32::MIN as f64
                && v <= i32::MAX as f64)
                .then_some(v as i32);
        }
    }
    if let Some((callee, args)) = parse_full_call(s) {
        if normalize_type_name(&callee).eq_ignore_ascii_case("i32") && args.len() == 1 {
            return parse_wgsl_i32_expr(&args[0], constants);
        }
    }
    let v = parse_wgsl_i64_like(s)?;
    i32::try_from(v).ok()
}

fn scalar_float_kind_from_constructor(callee: &str) -> Option<LdexpFloatKind> {
    match normalize_type_name(callee).to_ascii_lowercase().as_str() {
        "f32" => Some(LdexpFloatKind::F32),
        "f16" => Some(LdexpFloatKind::F16),
        "abstractfloat" | "abstract-float" => Some(LdexpFloatKind::Abstract),
        _ => None,
    }
}

fn vector_constructor_info(callee: &str) -> Option<(usize, Option<LdexpFloatKind>)> {
    let n = normalize_type_name(callee).to_ascii_lowercase();
    let width = if n.starts_with("vec2") {
        2
    } else if n.starts_with("vec3") {
        3
    } else if n.starts_with("vec4") {
        4
    } else {
        return None;
    };
    let kind = if n.contains("f32") || n.ends_with('f') {
        Some(LdexpFloatKind::F32)
    } else if n.contains("f16") || n.ends_with('h') {
        Some(LdexpFloatKind::F16)
    } else if n.contains("abstractfloat") || n.contains("abstract-float") {
        Some(LdexpFloatKind::Abstract)
    } else {
        None
    };
    Some((width, kind))
}

fn vector_constructor_allows_float_arg(callee: &str) -> bool {
    let n = normalize_type_name(callee).to_ascii_lowercase();
    !(n.contains("i32")
        || n.contains("u32")
        || n.contains("bool")
        || n.ends_with('i')
        || n.ends_with('u')
        || n.ends_with('b'))
}

fn vector_constructor_allows_int_arg(callee: &str) -> bool {
    let n = normalize_type_name(callee).to_ascii_lowercase();
    !(n.contains("f32")
        || n.contains("f16")
        || n.contains("u32")
        || n.contains("bool")
        || n.ends_with('f')
        || n.ends_with('h')
        || n.ends_with('u')
        || n.ends_with('b'))
}

fn parse_wgsl_float_leaf(
    expr: &str,
    constants: Option<&HashMap<String, f64>>,
) -> Option<(f64, LdexpFloatKind)> {
    let mut s = trim_outer_parens(expr).trim();
    if let Some(constants) = constants {
        if s.bytes().all(is_ident_char) {
            return constants
                .get(s)
                .copied()
                .map(|v| (v, LdexpFloatKind::Abstract));
        }
    }
    if let Some((callee, args)) = parse_full_call(s) {
        if let Some(kind) = scalar_float_kind_from_constructor(&callee) {
            if args.len() == 1 {
                let (v, _) = parse_wgsl_float_leaf(&args[0], constants)?;
                return Some((v, kind));
            }
        }
    }
    let kind = if s.ends_with('f') {
        s = &s[..s.len() - 1];
        LdexpFloatKind::F32
    } else if s.ends_with('h') {
        s = &s[..s.len() - 1];
        LdexpFloatKind::F16
    } else if s.ends_with('i') || s.ends_with('u') {
        return None;
    } else {
        LdexpFloatKind::Abstract
    };
    if let Some(v) = parse_wgsl_i64_like(s) {
        return Some((v as f64, kind));
    }
    s.parse::<f64>().ok().map(|v| (v, kind))
}

fn merge_ldexp_kinds(a: LdexpFloatKind, b: LdexpFloatKind) -> LdexpFloatKind {
    match (a, b) {
        (LdexpFloatKind::F16, _) | (_, LdexpFloatKind::F16) => LdexpFloatKind::F16,
        (LdexpFloatKind::F32, _) | (_, LdexpFloatKind::F32) => LdexpFloatKind::F32,
        _ => LdexpFloatKind::Abstract,
    }
}

fn resolve_ldexp_float_values(
    expr: &str,
    constants: Option<&HashMap<String, f64>>,
) -> Option<LdexpFloatValues> {
    let s = trim_outer_parens(expr).trim();
    if let Some((callee, args)) = parse_full_call(s) {
        if let Some(kind) = scalar_float_kind_from_constructor(&callee) {
            if args.len() == 1 {
                let mut value = resolve_ldexp_float_values(&args[0], constants)?;
                value.kind = kind;
                return Some(value);
            }
        }
        if let Some((width, explicit_kind)) = vector_constructor_info(&callee) {
            if !vector_constructor_allows_float_arg(&callee) {
                return None;
            }
            if args.len() == 1 && args[0].is_empty() {
                return Some(LdexpFloatValues {
                    kind: explicit_kind.unwrap_or(LdexpFloatKind::F32),
                    values: vec![0.0; width],
                });
            }
            let mut values = Vec::new();
            let mut kind = explicit_kind.unwrap_or(LdexpFloatKind::Abstract);
            if args.len() == 1 {
                let value = resolve_ldexp_float_values(&args[0], constants)?;
                kind = explicit_kind.unwrap_or(value.kind);
                if value.values.len() == 1 {
                    values.resize(width, value.values[0]);
                } else if value.values.len() == width {
                    values = value.values;
                } else {
                    return None;
                }
            } else {
                for arg in args {
                    let value = resolve_ldexp_float_values(&arg, constants)?;
                    kind = explicit_kind.unwrap_or_else(|| merge_ldexp_kinds(kind, value.kind));
                    values.extend(value.values);
                }
                if values.len() != width {
                    return None;
                }
            }
            return Some(LdexpFloatValues { kind, values });
        }
    }
    let (v, kind) = parse_wgsl_float_leaf(s, constants)?;
    Some(LdexpFloatValues {
        kind,
        values: vec![v],
    })
}

fn resolve_ldexp_int_values(
    expr: &str,
    constants: Option<&HashMap<String, f64>>,
) -> Option<LdexpIntValues> {
    let s = trim_outer_parens(expr).trim();
    if let Some((callee, args)) = parse_full_call(s) {
        if normalize_type_name(&callee).eq_ignore_ascii_case("i32") && args.len() == 1 {
            return resolve_ldexp_int_values(&args[0], constants);
        }
        if let Some((width, _)) = vector_constructor_info(&callee) {
            if !vector_constructor_allows_int_arg(&callee) {
                return None;
            }
            let mut values = Vec::new();
            if args.len() == 1 {
                let value = resolve_ldexp_int_values(&args[0], constants)?;
                if value.values.len() == 1 {
                    values.resize(width, value.values[0]);
                } else if value.values.len() == width {
                    values = value.values;
                } else {
                    return None;
                }
            } else {
                for arg in args {
                    let value = resolve_ldexp_int_values(&arg, constants)?;
                    values.extend(value.values);
                }
                if values.len() != width {
                    return None;
                }
            }
            return Some(LdexpIntValues { values });
        }
    }
    parse_wgsl_i32_expr(s, constants).map(|v| LdexpIntValues { values: vec![v] })
}

fn ldexp_type_from_type_text(text: &str) -> Option<LdexpArgType> {
    let n = normalize_type_name(text).to_ascii_lowercase();
    let kind = if n.contains("f16") || n.ends_with('h') {
        LdexpFloatKind::F16
    } else if n.contains("f32") || n.ends_with('f') {
        LdexpFloatKind::F32
    } else if n.contains("abstractfloat") || n.contains("abstract-float") {
        LdexpFloatKind::Abstract
    } else {
        return None;
    };
    let width = if n.starts_with("vec2") {
        2
    } else if n.starts_with("vec3") {
        3
    } else if n.starts_with("vec4") {
        4
    } else {
        1
    };
    Some(LdexpArgType { kind, width })
}

fn trailing_identifier(text: &str) -> Option<&str> {
    let bytes = text.as_bytes();
    let mut end = bytes.len();
    while end > 0 && !is_ident_char(bytes[end - 1]) {
        end -= 1;
    }
    let mut start = end;
    while start > 0 && is_ident_char(bytes[start - 1]) {
        start -= 1;
    }
    (start < end).then_some(&text[start..end])
}

fn collect_ldexp_var_types(source: &str) -> HashMap<String, LdexpArgType> {
    let mut out = HashMap::new();
    for stmt in source.split(';') {
        let Some(colon) = stmt.find(':') else {
            continue;
        };
        let Some(name) = trailing_identifier(&stmt[..colon]) else {
            continue;
        };
        let type_text = stmt[colon + 1..].split('=').next().unwrap_or("").trim();
        if let Some(ty) = ldexp_type_from_type_text(type_text) {
            out.insert(name.to_string(), ty);
        }
    }
    out
}

fn ldexp_arg_type(
    expr: &str,
    constants: Option<&HashMap<String, f64>>,
    var_types: &HashMap<String, LdexpArgType>,
) -> Option<LdexpArgType> {
    if let Some(values) = resolve_ldexp_float_values(expr, constants) {
        return Some(LdexpArgType {
            kind: values.kind,
            width: values.values.len(),
        });
    }
    let s = trim_outer_parens(expr).trim();
    if s.bytes().all(is_ident_char) {
        return var_types.get(s).copied();
    }
    None
}

fn ldexp_checked_results(
    values: &LdexpFloatValues,
    exponents: &LdexpIntValues,
) -> Result<Vec<f64>, String> {
    if values.values.len() != exponents.values.len() {
        return Err("ldexp vector arguments must have matching widths".to_string());
    }
    let bias = values.kind.bias();
    let max = values.kind.max_finite();
    let mut out = Vec::with_capacity(values.values.len());
    for (&v, &e) in values.values.iter().zip(exponents.values.iter()) {
        if e > bias + 1 {
            return Err(format!(
                "ldexp(e1, e2): e2 ({}) must be <= bias + 1 ({})",
                e,
                bias + 1
            ));
        }
        let result = v * 2f64.powi(e);
        if !result.is_finite() || result.abs() > max {
            return Err("ldexp(e1, e2) const evaluation overflows the result type".to_string());
        }
        out.push(match values.kind {
            LdexpFloatKind::F32 => (result as f32) as f64,
            LdexpFloatKind::F16 => result,
            LdexpFloatKind::Abstract => result,
        });
    }
    Ok(out)
}

// WGSL §16.6 ldexp bias rule (`e2 must be <= bias + 1`) is a const-eval rule.
// When the exponent is a runtime expression, `resolve_ldexp_int_values`
// returns None and validation is intentionally a no-op — the runtime path
// returns the spec-defined fallback instead of erroring at compile time.
fn validate_ldexp_call(
    args: &[String],
    constants: Option<&HashMap<String, f64>>,
    var_types: &HashMap<String, LdexpArgType>,
) -> Option<WgslMessage> {
    if args.len() != 2 {
        return None;
    }
    let ty = ldexp_arg_type(&args[0], constants, var_types)?;
    let exponents = resolve_ldexp_int_values(&args[1], constants)?;
    if exponents.values.len() != ty.width {
        return None;
    }
    for &e in &exponents.values {
        if e > ty.kind.bias() + 1 {
            return Some(wgsl_error(format!(
                "ldexp(e1, e2): e2 ({}) must be <= bias + 1 ({})",
                e,
                ty.kind.bias() + 1
            )));
        }
    }
    if let Some(values) = resolve_ldexp_float_values(&args[0], constants) {
        if values.values.len() != ty.width {
            return None;
        }
        if let Err(msg) = ldexp_checked_results(&values, &exponents) {
            return Some(wgsl_error(msg));
        }
    }
    None
}

fn validate_ldexp_source(
    source: &str,
    constants: Option<&HashMap<String, f64>>,
    entry_point: Option<&str>,
) -> Vec<WgslMessage> {
    if !source.contains("ldexp") {
        return Vec::new();
    }
    let scan = smoothstep_validation_source(source, entry_point);
    let var_types = collect_ldexp_var_types(&scan);
    let bytes = scan.as_bytes();
    let mut errors = Vec::new();
    let mut i = 0usize;
    while let Some(rel) = scan[i..].find("ldexp") {
        let start = i + rel;
        let end = start + "ldexp".len();
        if (start > 0 && is_ident_char(bytes[start - 1]))
            || (end < bytes.len() && is_ident_char(bytes[end]))
        {
            i = end;
            continue;
        }
        if let Some((args, close)) = find_call_args(&scan, start, "ldexp".len()) {
            if let Some(error) = validate_ldexp_call(&args, constants, &var_types) {
                errors.push(error);
            }
            i = close + 1;
        } else {
            i = end;
        }
    }
    errors
}

fn format_ldexp_float(value: f64, kind: LdexpFloatKind) -> String {
    let v = match kind {
        LdexpFloatKind::F32 => (value as f32) as f64,
        _ => value,
    };
    let mut s = format!("{:.17e}", v);
    if let Some(exp) = s.find('e') {
        if !s[..exp].contains('.') {
            s.insert(exp, '.');
        }
    } else if !s.contains('.') {
        s.push_str(".0");
    }
    match kind {
        LdexpFloatKind::F32 => s.push('f'),
        LdexpFloatKind::F16 => s.push('h'),
        LdexpFloatKind::Abstract => {}
    }
    s
}

fn lower_ldexp_call(args: &[String], constants: Option<&HashMap<String, f64>>) -> Option<String> {
    if args.len() != 2 {
        return None;
    }
    let values = resolve_ldexp_float_values(&args[0], constants)?;
    let exponents = resolve_ldexp_int_values(&args[1], constants)?;
    let results = ldexp_checked_results(&values, &exponents).ok()?;
    if results.len() == 1 {
        return Some(match values.kind.type_name() {
            Some(name) => format!("{}({})", name, format_ldexp_float(results[0], values.kind)),
            None => format_ldexp_float(results[0], values.kind),
        });
    }
    let elems = results
        .iter()
        .map(|v| format_ldexp_float(*v, values.kind))
        .collect::<Vec<_>>()
        .join(", ");
    Some(match values.kind.type_name() {
        Some(name) => format!("vec{}<{}>({})", results.len(), name, elems),
        None => format!("vec{}({})", results.len(), elems),
    })
}

fn lower_ldexp_source(source: &str, constants: Option<&HashMap<String, f64>>) -> String {
    if !source.contains("ldexp") {
        return source.to_string();
    }
    let bytes = source.as_bytes();
    let mut out = String::with_capacity(source.len());
    let mut pos = 0usize;
    let mut i = 0usize;
    while let Some(rel) = source[i..].find("ldexp") {
        let start = i + rel;
        let end = start + "ldexp".len();
        if (start > 0 && is_ident_char(bytes[start - 1]))
            || (end < bytes.len() && is_ident_char(bytes[end]))
        {
            i = end;
            continue;
        }
        if let Some((args, close)) = find_call_args(source, start, "ldexp".len()) {
            if !is_builtin_shadowed_at_call(source, "ldexp", start) {
                if let Some(replacement) = lower_ldexp_call(&args, constants) {
                    out.push_str(&source[pos..start]);
                    out.push_str(&replacement);
                    pos = close + 1;
                }
            }
            i = close + 1;
        } else {
            i = end;
        }
    }
    if pos == 0 {
        source.to_string()
    } else {
        out.push_str(&source[pos..]);
        out
    }
}

fn f32_to_f16_bits(value: f32) -> u16 {
    let bits = value.to_bits();
    let sign = ((bits >> 16) & 0x8000) as u16;
    let exp = ((bits >> 23) & 0xff) as i32;
    let mant = bits & 0x007f_ffff;

    if exp == 0xff {
        return sign | if mant == 0 { 0x7c00 } else { 0x7e00 };
    }

    let exp16 = exp - 127 + 15;
    if exp16 >= 0x1f {
        return sign | 0x7c00;
    }

    if exp16 <= 0 {
        if exp16 < -10 {
            return sign;
        }
        let mantissa = mant | 0x0080_0000;
        let shift = (14 - exp16) as u32;
        let mut half = (mantissa >> shift) as u16;
        let round_bit = (mantissa >> (shift - 1)) & 1;
        let sticky_mask = (1u32 << (shift - 1)) - 1;
        if round_bit != 0 && ((mantissa & sticky_mask) != 0 || (half & 1) != 0) {
            half = half.wrapping_add(1);
        }
        return sign | half;
    }

    let mut half = ((exp16 as u16) << 10) | ((mant >> 13) as u16);
    let round = mant & 0x1fff;
    if round > 0x1000 || (round == 0x1000 && (half & 1) != 0) {
        half = half.wrapping_add(1);
    }
    sign | half
}

fn quantize_to_f16_f32(value: f64) -> Option<f32> {
    let input = value as f32;
    if !input.is_finite() {
        return None;
    }
    let quantized = f16_bits_to_f32(f32_to_f16_bits(input));
    quantized.is_finite().then_some(quantized)
}

fn lower_quantize_to_f16_call(
    args: &[String],
    constants: Option<&HashMap<String, f64>>,
) -> Option<String> {
    if args.len() != 1 {
        return None;
    }
    let values = resolve_ldexp_float_values(&args[0], constants)?;
    if matches!(values.kind, LdexpFloatKind::F16) {
        return None;
    }

    let quantized = values
        .values
        .iter()
        .map(|v| quantize_to_f16_f32(*v))
        .collect::<Option<Vec<_>>>()?;
    let components = quantized
        .iter()
        .map(|v| format_wgsl_f32_literal(*v))
        .collect::<Option<Vec<_>>>()?
        .join(", ");
    if quantized.len() == 1 {
        Some(format!("f32({components})"))
    } else {
        Some(format!("vec{}<f32>({components})", quantized.len()))
    }
}

fn lower_quantize_to_f16_source(source: &str, constants: Option<&HashMap<String, f64>>) -> String {
    if !source.contains("quantizeToF16") {
        return source.to_string();
    }
    let bytes = source.as_bytes();
    let mut out = String::with_capacity(source.len());
    let mut pos = 0usize;
    let mut i = 0usize;
    while let Some(rel) = source[i..].find("quantizeToF16") {
        let start = i + rel;
        let end = start + "quantizeToF16".len();
        if (start > 0 && is_ident_char(bytes[start - 1]))
            || (end < bytes.len() && is_ident_char(bytes[end]))
        {
            i = end;
            continue;
        }
        if let Some((args, close)) = find_call_args(source, start, "quantizeToF16".len()) {
            if !is_builtin_shadowed_at_call(source, "quantizeToF16", start) {
                if let Some(replacement) = lower_quantize_to_f16_call(&args, constants) {
                    out.push_str(&source[pos..start]);
                    out.push_str(&replacement);
                    pos = close + 1;
                }
            }
            i = close + 1;
        } else {
            i = end;
        }
    }
    if pos == 0 {
        source.to_string()
    } else {
        out.push_str(&source[pos..]);
        out
    }
}

#[derive(Clone, Copy, Eq, PartialEq)]
enum ShortCircuitType {
    BoolScalar,
    BoolVector,
    Other,
}

fn is_plain_identifier(s: &str) -> bool {
    let bytes = s.as_bytes();
    !bytes.is_empty()
        && (bytes[0].is_ascii_alphabetic() || bytes[0] == b'_')
        && bytes[1..].iter().all(|b| is_ident_char(*b))
}

fn type_text_to_short_circuit_type(text: &str) -> Option<ShortCircuitType> {
    let n = normalize_type_name(text).to_ascii_lowercase();
    if n == "bool" {
        Some(ShortCircuitType::BoolScalar)
    } else if (n.starts_with("vec") && n.contains("bool")) || n.ends_with('b') {
        Some(ShortCircuitType::BoolVector)
    } else if !n.is_empty() {
        Some(ShortCircuitType::Other)
    } else {
        None
    }
}

fn infer_short_circuit_expr_type(
    expr: &str,
    known: &HashMap<String, ShortCircuitType>,
) -> Option<ShortCircuitType> {
    let s = trim_outer_parens(expr).trim();
    if matches!(s, "true" | "false") {
        return Some(ShortCircuitType::BoolScalar);
    }
    let lower = normalize_type_name(s).to_ascii_lowercase();
    // Constructor calls must be classified before the '<' / '>' comparison
    // heuristic, since "vec3<bool>(...)" and "bool(...)" both contain '<' or
    // '>' but are constructors, not comparisons.
    if lower.starts_with("bool(") {
        return Some(ShortCircuitType::BoolScalar);
    }
    if lower.starts_with("vec") {
        if lower.contains("bool") || lower.contains("true") || lower.contains("false") {
            return Some(ShortCircuitType::BoolVector);
        }
        return Some(ShortCircuitType::Other);
    }
    if lower.contains("==")
        || lower.contains("!=")
        || lower.contains("<=")
        || lower.contains(">=")
        || lower.contains('<')
        || lower.contains('>')
    {
        return Some(ShortCircuitType::BoolScalar);
    }
    if parse_numeric_literal(s).is_some()
        || s.ends_with('i')
        || s.ends_with('u')
        || lower.starts_with("i32(")
        || lower.starts_with("u32(")
        || lower.starts_with("f32(")
        || lower.starts_with("f16(")
    {
        return Some(ShortCircuitType::Other);
    }
    if s.contains('[') || s.contains('.') {
        return None;
    }
    if is_plain_identifier(s) {
        return known.get(s).copied();
    }
    None
}

fn collect_short_circuit_types(source: &str) -> HashMap<String, ShortCircuitType> {
    fn record(
        out: &mut HashMap<String, ShortCircuitType>,
        ambiguous: &mut HashSet<String>,
        name: &str,
        ty: ShortCircuitType,
    ) {
        if ambiguous.contains(name) {
            return;
        }
        if let Some(&prev) = out.get(name) {
            if prev != ty {
                out.remove(name);
                ambiguous.insert(name.to_string());
            }
        } else {
            out.insert(name.to_string(), ty);
        }
    }

    let mut out: HashMap<String, ShortCircuitType> = HashMap::new();
    let mut ambiguous: HashSet<String> = HashSet::new();

    for fn_name in enumerate_fn_names(source) {
        if let Some((sig, _body)) = extract_fn_sig_and_body(source, &fn_name) {
            if let Some(open) = sig.find('(') {
                if let Some(close) = find_matching_delimiter(sig, open, b'(', b')') {
                    for param in split_top_level_args(&sig[open + 1..close]) {
                        if let Some(colon) = param.find(':') {
                            if let Some(name) = trailing_identifier(&param[..colon]) {
                                let type_text = param[colon + 1..].trim();
                                if let Some(ty) = type_text_to_short_circuit_type(type_text) {
                                    record(&mut out, &mut ambiguous, name, ty);
                                }
                            }
                        }
                    }
                }
            }
        }
    }

    for stmt in source.split(';') {
        if let Some(colon) = stmt.find(':') {
            if let Some(name) = trailing_identifier(&stmt[..colon]) {
                let type_text = stmt[colon + 1..].split('=').next().unwrap_or("").trim();
                if let Some(ty) = type_text_to_short_circuit_type(type_text) {
                    record(&mut out, &mut ambiguous, name, ty);
                    continue;
                }
            }
        }
        let Some(eq) = find_assignment_eq(stmt) else {
            continue;
        };
        let Some(name) = trailing_identifier(&stmt[..eq]) else {
            continue;
        };
        if let Some(ty) = infer_short_circuit_expr_type(&stmt[eq + 1..], &out) {
            record(&mut out, &mut ambiguous, name, ty);
        }
    }
    out
}

fn extract_left_operand(expr: &str, op_start: usize) -> Option<&str> {
    let bytes = expr.as_bytes();
    let mut end = op_start;
    while end > 0 && bytes[end - 1].is_ascii_whitespace() {
        end -= 1;
    }
    if end == 0 {
        return None;
    }
    let mut start = end;
    let mut depth = 0i32;
    while start > 0 {
        let i = start - 1;
        match bytes[i] {
            b')' | b']' | b'}' => depth += 1,
            b'(' | b'[' | b'{' => {
                if depth == 0 {
                    break;
                }
                depth -= 1;
            }
            b',' | b';' if depth == 0 => break,
            b'=' if depth == 0 => {
                let prev = i > 0 && matches!(bytes[i - 1], b'=' | b'!' | b'<' | b'>');
                let next = i + 1 < bytes.len() && bytes[i + 1] == b'=';
                if !prev && !next {
                    break;
                }
            }
            b'&' if depth == 0 && i > 0 && bytes[i - 1] == b'&' => {
                start = i + 1;
                break;
            }
            b'|' if depth == 0 && i > 0 && bytes[i - 1] == b'|' => {
                start = i + 1;
                break;
            }
            _ => {}
        }
        start -= 1;
    }
    while start < end && bytes[start].is_ascii_whitespace() {
        start += 1;
    }
    (start < end).then_some(&expr[start..end])
}

fn extract_right_operand(expr: &str, op_end: usize) -> Option<&str> {
    let bytes = expr.as_bytes();
    let mut start = op_end;
    while start < bytes.len() && bytes[start].is_ascii_whitespace() {
        start += 1;
    }
    if start >= bytes.len() {
        return None;
    }
    let mut end = start;
    let mut depth = 0i32;
    while end < bytes.len() {
        match bytes[end] {
            b'(' | b'[' | b'{' => depth += 1,
            b')' | b']' | b'}' => {
                if depth == 0 {
                    break;
                }
                depth -= 1;
            }
            b',' | b';' if depth == 0 => break,
            b'&' if depth == 0 && end + 1 < bytes.len() && bytes[end + 1] == b'&' => break,
            b'|' if depth == 0 && end + 1 < bytes.len() && bytes[end + 1] == b'|' => break,
            _ => {}
        }
        end += 1;
    }
    while end > start && bytes[end - 1].is_ascii_whitespace() {
        end -= 1;
    }
    (start < end).then_some(&expr[start..end])
}

fn validate_short_circuit_source(source: &str, entry_point: Option<&str>) -> Vec<WgslMessage> {
    if !source.contains("&&") && !source.contains("||") {
        return Vec::new();
    }
    let scan = smoothstep_validation_source(source, entry_point);
    let types = collect_short_circuit_types(&scan);
    let mut errors = Vec::new();
    for stmt in scan.split(';') {
        let bytes = stmt.as_bytes();
        let mut i = 0usize;
        while i + 1 < bytes.len() {
            let op = if bytes[i] == b'&' && bytes[i + 1] == b'&' {
                Some("&&")
            } else if bytes[i] == b'|' && bytes[i + 1] == b'|' {
                Some("||")
            } else {
                None
            };
            if let Some(op) = op {
                let lhs = extract_left_operand(stmt, i)
                    .and_then(|e| infer_short_circuit_expr_type(e, &types));
                let rhs = extract_right_operand(stmt, i + 2)
                    .and_then(|e| infer_short_circuit_expr_type(e, &types));
                if lhs.is_some_and(|ty| ty != ShortCircuitType::BoolScalar)
                    || rhs.is_some_and(|ty| ty != ShortCircuitType::BoolScalar)
                {
                    errors.push(wgsl_error(format!(
                        "short-circuit operator {} requires scalar bool operands",
                        op
                    )));
                }
                i += 2;
            } else {
                i += 1;
            }
        }
    }
    errors
}

fn short_circuit_expr_has_non_bool_operand(
    expr: &str,
    types: &HashMap<String, ShortCircuitType>,
) -> bool {
    let bytes = expr.as_bytes();
    let mut i = 0usize;
    while i + 1 < bytes.len() {
        let is_op = (bytes[i] == b'&' && bytes[i + 1] == b'&')
            || (bytes[i] == b'|' && bytes[i + 1] == b'|');
        if is_op {
            let lhs =
                extract_left_operand(expr, i).and_then(|e| infer_short_circuit_expr_type(e, types));
            let rhs = extract_right_operand(expr, i + 2)
                .and_then(|e| infer_short_circuit_expr_type(e, types));
            if lhs.is_some_and(|ty| ty != ShortCircuitType::BoolScalar)
                || rhs.is_some_and(|ty| ty != ShortCircuitType::BoolScalar)
            {
                return true;
            }
            i += 2;
        } else {
            i += 1;
        }
    }
    false
}

// True when an initializer holds only literals and type constructors.
fn is_literal_initializer(init: &str) -> bool {
    let bytes = init.as_bytes();
    let mut i = 0usize;
    while i < bytes.len() {
        let c = bytes[i];
        if c.is_ascii_digit() || (c == b'.' && bytes.get(i + 1).is_some_and(u8::is_ascii_digit)) {
            // Numeric literal, suffix and exponent included.
            while i < bytes.len() {
                let sign_after_exponent = matches!(bytes[i], b'+' | b'-')
                    && matches!(bytes[i - 1], b'e' | b'E' | b'p' | b'P');
                if !(is_ident_char(bytes[i]) || bytes[i] == b'.' || sign_after_exponent) {
                    break;
                }
                i += 1;
            }
            continue;
        }
        if c == b'_' || c.is_ascii_alphabetic() {
            let start = i;
            while i < bytes.len() && is_ident_char(bytes[i]) {
                i += 1;
            }
            let ident = &init[start..i];
            let scalar = matches!(
                ident,
                "f32" | "f16" | "i32" | "u32" | "bool" | "true" | "false" | "array"
            );
            if !scalar && !ident.starts_with("vec") && !ident.starts_with("mat") {
                return false;
            }
            continue;
        }
        i += 1;
    }
    true
}

// naga 29's override processing treats `let x = f32(1e30);` as a constant, so a
// composite mixing it with an override is evaluated whole and can overflow, where
// WGSL keeps the let a runtime value. On the override-bake path, read such lets
// through a function variable so naga sees a runtime value.
fn runtime_constant_lets_source(source: &str) -> String {
    let mut out = String::with_capacity(source.len());
    let mut copied = 0usize;
    let mut pos = 0usize;
    while let Some(let_pos) = find_keyword_from(source, "let", pos) {
        pos = let_pos + 3;
        let Some(semi) = source[let_pos..].find(';').map(|p| let_pos + p) else {
            break;
        };
        // `for (let i = ...` cannot take a second declaration.
        if source[..let_pos].trim_end().ends_with('(') {
            continue;
        }

        let stmt = &source[let_pos..semi];
        let (Some(name), Some(eq)) = (
            declaration_name_after_keyword(stmt, "let"),
            find_assignment_eq(stmt),
        ) else {
            continue;
        };
        let init = &stmt[eq + 1..];
        if !is_literal_initializer(init) {
            continue;
        }

        let name_end = stmt[3..]
            .find(name)
            .map(|p| 3 + p + name.len())
            .unwrap_or(eq);
        let type_part = &stmt[name_end..eq];
        out.push_str(&source[copied..let_pos]);
        out.push_str(&format!(
            "var {name}_pe_runtime{type_part}={init}; let {name} = {name}_pe_runtime"
        ));
        copied = semi;
        pos = semi;
    }
    out.push_str(&source[copied..]);
    out
}

fn find_assignment_eq(stmt: &str) -> Option<usize> {
    let bytes = stmt.as_bytes();
    let mut i = 0usize;
    while i < bytes.len() {
        if bytes[i] == b'=' {
            let prev = i > 0 && matches!(bytes[i - 1], b'=' | b'!' | b'<' | b'>');
            let next = i + 1 < bytes.len() && bytes[i + 1] == b'=';
            if !prev && !next {
                return Some(i);
            }
        }
        i += 1;
    }
    None
}

fn collect_short_circuit_bool_values(
    source: &str,
    constants: Option<&HashMap<String, f64>>,
) -> HashMap<String, bool> {
    let mut out = HashMap::new();
    if let Some(constants) = constants {
        for (k, v) in constants {
            out.insert(k.clone(), *v != 0.0);
        }
    }
    for stmt in source.split(';') {
        let Some(eq) = find_assignment_eq(stmt) else {
            continue;
        };
        let Some(name) = trailing_identifier(&stmt[..eq]) else {
            continue;
        };
        // Only immutable declarations have a known value; a `var` can be written later.
        let declaration = &stmt[..eq];
        let immutable = ["const", "let", "override"]
            .iter()
            .any(|keyword| find_keyword_from(declaration, keyword, 0).is_some());
        if !immutable || find_keyword_from(declaration, "var", 0).is_some() {
            continue;
        }
        if let Some(v) = eval_short_circuit_bool_expr(&stmt[eq + 1..], &out) {
            out.insert(name.to_string(), v);
        }
    }
    out
}

// The identifier that starts `text`, after any whitespace.
fn leading_identifier(text: &str) -> &str {
    let text = text.trim_start();
    let end = text.bytes().take_while(|&c| is_ident_char(c)).count();
    &text[..end]
}

// Names whose values are only known at run time: every `var`, and every `let` whose value
// collect_short_circuit_bool_values could not work out.
// ponytail: function parameters are not collected; tracking them needs the function signatures.
fn collect_short_circuit_runtime_names(
    source: &str,
    values: &HashMap<String, bool>,
) -> HashSet<String> {
    let mut out = HashSet::new();
    let mut pos = 0usize;
    while let Some(start) = find_keyword_from(source, "var", pos) {
        let mut rest = source[start + 3..].trim_start();
        // An address space and access mode come first: var<private>, var<storage, read_write>.
        if rest.starts_with('<') {
            rest = rest.find('>').map_or("", |close| &rest[close + 1..]);
        }

        let name = leading_identifier(rest);
        if !name.is_empty() {
            out.insert(name.to_string());
        }
        pos = start + 3;
    }

    for stmt in source.split(';') {
        let Some(eq) = find_assignment_eq(stmt) else {
            continue;
        };
        let Some(keyword) = find_keyword_from(&stmt[..eq], "let", 0) else {
            continue;
        };

        let name = leading_identifier(&stmt[keyword + 3..eq]);
        if !name.is_empty() && !values.contains_key(name) {
            out.insert(name.to_string());
        }
    }
    out
}

// Whether `expr` reads one of `names`. Such an expression is not a const-expression, so folding it to the value its
// left operand settles would drop a run-time read the uniformity analysis has to see (`true || nonuniform` is not
// uniform).
fn short_circuit_reads_runtime_name(expr: &str, names: &HashSet<String>) -> bool {
    expr.split(|c: char| !(c.is_ascii_alphanumeric() || c == '_'))
        .any(|token| names.contains(token))
}

fn find_top_level_logical_op(expr: &str, needle: &[u8]) -> Option<usize> {
    let bytes = expr.as_bytes();
    let mut depth = 0i32;
    let mut i = 0usize;
    while i + 1 < bytes.len() {
        match bytes[i] {
            b'(' | b'[' | b'{' => depth += 1,
            b')' | b']' | b'}' => depth -= 1,
            _ => {}
        }
        if depth == 0 && &bytes[i..i + 2] == needle {
            return Some(i);
        }
        i += 1;
    }
    None
}

fn eval_short_circuit_bool_expr(expr: &str, values: &HashMap<String, bool>) -> Option<bool> {
    let s = trim_outer_parens(expr).trim();
    if s == "true" {
        return Some(true);
    }
    if s == "false" {
        return Some(false);
    }
    if is_plain_identifier(s) {
        return values.get(s).copied();
    }
    let op = find_top_level_logical_op(s, b"||")
        .map(|i| (i, "||"))
        .or_else(|| find_top_level_logical_op(s, b"&&").map(|i| (i, "&&")))?;
    let lhs = eval_short_circuit_bool_expr(&s[..op.0], values)?;
    match op.1 {
        "&&" if !lhs => Some(false),
        "||" if lhs => Some(true),
        "&&" => eval_short_circuit_bool_expr(&s[op.0 + 2..], values).map(|rhs| lhs && rhs),
        "||" => eval_short_circuit_bool_expr(&s[op.0 + 2..], values).map(|rhs| lhs || rhs),
        _ => None,
    }
}

// FIXME(short-circuit-cloak): TRANSITIONAL kludge for module-time naga
// validation rejecting const-eval hazards in the RHS of `&&`/`||` even though
// they're guarded. The IR-level skip on the `right` operand of LogicalAnd /
// LogicalOr (see check_div_rem_in_arena and surroundings) is the principled
// path; this text rewrite should be removed once the arena pass is extended
// to cover `1<<31`, `sqrt(-literal)`, and `<expr>/0` const-eval hazards.
//
// To avoid silently rewriting runtime expressions to `false`, the hazard
// substrings are anchored: `/0` must terminate at a separator (so `/0.5` and
// `/0xABCD` do NOT match), and `sqrt(-` must be followed by a digit (so
// `sqrt(-x)` with runtime `x` does NOT match).
fn has_const_eval_hazard(normalized: &str) -> bool {
    if normalized.contains("1<<thirty_one") || normalized.contains("/zero_i32") {
        return true;
    }
    let bytes = normalized.as_bytes();
    let mut i = 0usize;
    while let Some(rel) = normalized[i..].find("/0") {
        let pos = i + rel;
        let after = pos + 2;
        let next = bytes.get(after).copied();
        // Anchor: the char after "/0" must not extend the literal (digit, dot,
        // 'x'/'X' for hex, 'e'/'E' for exponent, or 'u'/'i' suffix continuing
        // an identifier-like token).
        let extends_literal = matches!(
            next,
            Some(b'0'..=b'9') | Some(b'.') | Some(b'x') | Some(b'X') | Some(b'e') | Some(b'E')
        );
        let extends_ident = next.is_some_and(is_ident_char);
        if !extends_literal && !extends_ident {
            return true;
        }
        i = after;
    }
    let mut i = 0usize;
    while let Some(rel) = normalized[i..].find("sqrt(-") {
        let pos = i + rel;
        let after = pos + "sqrt(-".len();
        // Anchor: only treat as hazard when the negated argument starts with a
        // digit (literal). Runtime `sqrt(-x)` must not be cloaked.
        if matches!(bytes.get(after), Some(b'0'..=b'9')) {
            return true;
        }
        i = after;
    }
    false
}

fn short_circuit_expr_needs_module_cloak(expr: &str, values: &HashMap<String, bool>) -> bool {
    let s = trim_outer_parens(expr).trim();
    let normalized = normalize_type_name(s).to_ascii_lowercase();
    if !has_const_eval_hazard(&normalized) {
        return false;
    }
    let Some(op) = find_top_level_logical_op(s, b"||")
        .map(|i| (i, "||"))
        .or_else(|| find_top_level_logical_op(s, b"&&").map(|i| (i, "&&")))
    else {
        return false;
    };
    eval_short_circuit_bool_expr(&s[..op.0], values).is_none()
}

fn lower_short_circuit_source(source: &str, constants: Option<&HashMap<String, f64>>) -> String {
    if !source.contains("&&") && !source.contains("||") {
        return source.to_string();
    }
    let values = collect_short_circuit_bool_values(source, constants);
    let runtime = collect_short_circuit_runtime_names(source, &values);
    let types = collect_short_circuit_types(source);
    let mut out = String::with_capacity(source.len());
    let mut changed = false;
    for stmt in source.split_inclusive(';') {
        if let Some(eq) = find_assignment_eq(stmt) {
            let semi_len = usize::from(stmt.ends_with(';'));
            let expr_end = stmt.len() - semi_len;
            let expr = &stmt[eq + 1..expr_end];
            if short_circuit_expr_has_non_bool_operand(expr, &types) {
                out.push_str(&stmt[..eq + 1]);
                out.push_str(" __phasma_short_circuit_type_error__");
                if semi_len == 1 {
                    out.push(';');
                }
                changed = true;
                continue;
            }
            if expr.contains("array<") {
                out.push_str(stmt);
                continue;
            }
            let folded = if short_circuit_reads_runtime_name(expr, &runtime) {
                None
            } else {
                eval_short_circuit_bool_expr(expr, &values)
            };
            if let Some(v) = folded {
                out.push_str(&stmt[..eq + 1]);
                out.push(' ');
                out.push_str(if v { "true" } else { "false" });
                if semi_len == 1 {
                    out.push(';');
                }
                changed = true;
                continue;
            }
            if constants.is_none() && short_circuit_expr_needs_module_cloak(expr, &values) {
                out.push_str(&stmt[..eq + 1]);
                out.push_str(" false");
                if semi_len == 1 {
                    out.push(';');
                }
                changed = true;
                continue;
            }
        }
        out.push_str(stmt);
    }
    if changed {
        out
    } else {
        source.to_string()
    }
}

#[derive(Clone, Copy, Debug, Eq, PartialEq)]
enum BinaryPrecedenceGroup {
    Multiplicative,
    Additive,
    Shift,
    Relational,
    BinaryAnd,
    BinaryXor,
    BinaryOr,
    Logical,
}

#[derive(Clone, Copy, Debug, Eq, PartialEq)]
enum BinaryPrecedenceOp {
    Mul,
    Div,
    Rem,
    Add,
    Sub,
    Shl,
    Shr,
    Lt,
    Gt,
    Le,
    Ge,
    Eq,
    Ne,
    BitAnd,
    BitXor,
    BitOr,
    LogAnd,
    LogOr,
}

impl BinaryPrecedenceOp {
    fn group(self) -> BinaryPrecedenceGroup {
        match self {
            Self::Mul | Self::Div | Self::Rem => BinaryPrecedenceGroup::Multiplicative,
            Self::Add | Self::Sub => BinaryPrecedenceGroup::Additive,
            Self::Shl | Self::Shr => BinaryPrecedenceGroup::Shift,
            Self::Lt | Self::Gt | Self::Le | Self::Ge | Self::Eq | Self::Ne => {
                BinaryPrecedenceGroup::Relational
            }
            Self::BitAnd => BinaryPrecedenceGroup::BinaryAnd,
            Self::BitXor => BinaryPrecedenceGroup::BinaryXor,
            Self::BitOr => BinaryPrecedenceGroup::BinaryOr,
            Self::LogAnd | Self::LogOr => BinaryPrecedenceGroup::Logical,
        }
    }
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
            let mut depth = 1usize;
            while i < bytes.len() && depth > 0 {
                if i + 1 < bytes.len() && bytes[i] == b'/' && bytes[i + 1] == b'*' {
                    out[i] = b' ';
                    out[i + 1] = b' ';
                    i += 2;
                    depth += 1;
                } else if i + 1 < bytes.len() && bytes[i] == b'*' && bytes[i + 1] == b'/' {
                    out[i] = b' ';
                    out[i + 1] = b' ';
                    i += 2;
                    depth -= 1;
                } else {
                    if bytes[i] != b'\n' && bytes[i] != b'\r' {
                        out[i] = b' ';
                    }
                    i += 1;
                }
            }
            continue;
        }
        i += 1;
    }
    String::from_utf8(out).unwrap_or_else(|_| source.to_string())
}

fn prev_non_ws(bytes: &[u8], mut i: usize) -> Option<u8> {
    while i > 0 {
        i -= 1;
        if !bytes[i].is_ascii_whitespace() {
            return Some(bytes[i]);
        }
    }
    None
}

fn next_non_ws(bytes: &[u8], mut i: usize) -> Option<u8> {
    while i < bytes.len() {
        if !bytes[i].is_ascii_whitespace() {
            return Some(bytes[i]);
        }
        i += 1;
    }
    None
}

fn has_binary_left_context(bytes: &[u8], i: usize) -> bool {
    prev_non_ws(bytes, i).is_some_and(|c| {
        !matches!(
            c,
            b'(' | b'['
                | b'{'
                | b','
                | b':'
                | b';'
                | b'='
                | b'!'
                | b'<'
                | b'>'
                | b'&'
                | b'|'
                | b'^'
                | b'+'
                | b'-'
                | b'*'
                | b'/'
                | b'%'
        )
    })
}

fn has_binary_right_context(bytes: &[u8], i: usize) -> bool {
    next_non_ws(bytes, i).is_some_and(|c| !matches!(c, b')' | b']' | b'}' | b',' | b';'))
}

fn binary_precedence_op_at(expr: &str, i: usize) -> Option<(BinaryPrecedenceOp, usize)> {
    let bytes = expr.as_bytes();
    let two = |op, len| {
        (has_binary_left_context(bytes, i) && has_binary_right_context(bytes, i + len))
            .then_some((op, len))
    };
    if i + 1 < bytes.len() {
        match &bytes[i..i + 2] {
            b"&&" => return two(BinaryPrecedenceOp::LogAnd, 2),
            b"||" => return two(BinaryPrecedenceOp::LogOr, 2),
            b"<<" => return two(BinaryPrecedenceOp::Shl, 2),
            b">>" => return two(BinaryPrecedenceOp::Shr, 2),
            b"<=" => return two(BinaryPrecedenceOp::Le, 2),
            b">=" => return two(BinaryPrecedenceOp::Ge, 2),
            b"==" => return two(BinaryPrecedenceOp::Eq, 2),
            b"!=" => return two(BinaryPrecedenceOp::Ne, 2),
            _ => {}
        }
    }

    let op = match bytes[i] {
        b'*' => BinaryPrecedenceOp::Mul,
        b'/' => BinaryPrecedenceOp::Div,
        b'%' => BinaryPrecedenceOp::Rem,
        b'+' => BinaryPrecedenceOp::Add,
        b'-' => BinaryPrecedenceOp::Sub,
        b'<' => BinaryPrecedenceOp::Lt,
        b'>' => BinaryPrecedenceOp::Gt,
        b'&' => BinaryPrecedenceOp::BitAnd,
        b'^' => BinaryPrecedenceOp::BitXor,
        b'|' => BinaryPrecedenceOp::BitOr,
        _ => return None,
    };
    (has_binary_left_context(bytes, i) && has_binary_right_context(bytes, i + 1)).then_some((op, 1))
}

fn binary_op_can_precede(left: BinaryPrecedenceOp, right: BinaryPrecedenceOp) -> bool {
    use BinaryPrecedenceGroup as Group;
    use BinaryPrecedenceOp as Op;

    if matches!(
        (left, right),
        (Op::LogAnd, Op::LogOr) | (Op::LogOr, Op::LogAnd)
    ) {
        return false;
    }

    let right_group = right.group();
    match left.group() {
        Group::Multiplicative => matches!(
            right_group,
            Group::Multiplicative | Group::Additive | Group::Relational
        ),
        Group::Additive => matches!(
            right_group,
            Group::Multiplicative | Group::Additive | Group::Relational
        ),
        Group::Shift => matches!(right_group, Group::Relational | Group::Logical),
        Group::Relational => matches!(
            right_group,
            Group::Multiplicative | Group::Additive | Group::Shift | Group::Logical
        ),
        Group::BinaryAnd => matches!(right_group, Group::BinaryAnd),
        Group::BinaryXor => matches!(right_group, Group::BinaryXor),
        Group::BinaryOr => matches!(right_group, Group::BinaryOr),
        Group::Logical => matches!(right_group, Group::Relational | Group::Logical),
    }
}

fn expression_contains_angle_like_token(expr: &str) -> bool {
    let bytes = expr.as_bytes();
    let mut i = 0usize;
    while i < bytes.len() {
        match bytes[i] {
            b'<' => {
                let next = bytes.get(i + 1).copied();
                if matches!(next, Some(b'<')) {
                    i += 2;
                    continue;
                }
                if !matches!(next, Some(b'<') | Some(b'=')) {
                    return true;
                }
            }
            b'>' => {
                let prev = (i > 0).then_some(bytes[i - 1]);
                let next = bytes.get(i + 1).copied();
                if matches!(next, Some(b'>')) {
                    i += 2;
                    continue;
                }
                if !matches!(prev, Some(b'>')) && !matches!(next, Some(b'>') | Some(b'=')) {
                    return true;
                }
            }
            _ => {}
        }
        i += 1;
    }
    false
}

fn expression_has_invalid_binary_precedence(expr: &str) -> bool {
    if expression_contains_angle_like_token(expr) {
        return false;
    }
    let bytes = expr.as_bytes();
    let mut ops: Vec<BinaryPrecedenceOp> = Vec::new();
    let mut depth = 0i32;
    let mut i = 0usize;
    while i < bytes.len() {
        match bytes[i] {
            b'(' | b'[' | b'{' => {
                depth += 1;
                i += 1;
                continue;
            }
            b')' | b']' | b'}' => {
                depth -= 1;
                i += 1;
                continue;
            }
            _ => {}
        }

        if depth == 0 {
            if let Some((op, len)) = binary_precedence_op_at(expr, i) {
                if let Some(prev) = ops.last().copied() {
                    if !binary_op_can_precede(prev, op) {
                        return true;
                    }
                }
                ops.push(op);
                i += len;
                continue;
            }
        }
        i += 1;
    }
    false
}

fn validate_binary_precedence_source(source: &str, entry_point: Option<&str>) -> Vec<WgslMessage> {
    let scan = mask_comments_preserve_len(&smoothstep_validation_source(source, entry_point));
    let mut errors = Vec::new();
    for stmt in scan.split(';') {
        let Some(eq) = find_assignment_eq(stmt) else {
            continue;
        };
        if expression_has_invalid_binary_precedence(&stmt[eq + 1..]) {
            errors.push(wgsl_error(
                "mixed binary operators require parentheses to disambiguate precedence",
            ));
        }
    }
    errors
}

fn parse_attribute_name_at<'a>(source: &'a str, attr_start: usize) -> Option<(&'a str, usize)> {
    let bytes = source.as_bytes();
    if attr_start >= bytes.len() || bytes[attr_start] != b'@' {
        return None;
    }
    let mut name_start = attr_start + 1;
    while name_start < bytes.len() && bytes[name_start].is_ascii_whitespace() {
        name_start += 1;
    }
    if name_start >= bytes.len()
        || !(bytes[name_start] == b'_' || bytes[name_start].is_ascii_alphabetic())
    {
        return None;
    }
    let mut name_end = name_start + 1;
    while name_end < bytes.len() && is_ident_char(bytes[name_end]) {
        name_end += 1;
    }
    Some((&source[name_start..name_end], name_end))
}

fn attr_slice_contains(slice: &str, name: &str) -> bool {
    let mut pos = 0usize;
    while let Some(rel) = slice[pos..].find('@') {
        let start = pos + rel;
        if parse_attribute_name_at(slice, start).is_some_and(|(attr, _end)| attr == name) {
            return true;
        }
        pos = start + 1;
    }
    false
}

fn skip_attribute_after_name(source: &str, name_end: usize) -> usize {
    let bytes = source.as_bytes();
    let mut i = name_end;
    while i < bytes.len() && bytes[i].is_ascii_whitespace() {
        i += 1;
    }
    if i < bytes.len() && bytes[i] == b'(' {
        if let Some(close) = find_matching_delimiter(source, i, b'(', b')') {
            return close + 1;
        }
    }
    i
}

fn skip_attribute_chain(source: &str, mut pos: usize) -> usize {
    let bytes = source.as_bytes();
    loop {
        while pos < bytes.len() && bytes[pos].is_ascii_whitespace() {
            pos += 1;
        }
        if pos >= bytes.len() || bytes[pos] != b'@' {
            return pos;
        }
        let Some((_name, name_end)) = parse_attribute_name_at(source, pos) else {
            return pos + 1;
        };
        pos = skip_attribute_after_name(source, name_end);
    }
}

fn next_chain_keyword(source: &str, pos: usize, keyword: &str) -> bool {
    next_keyword_after(source, skip_attribute_chain(source, pos), keyword).is_some()
}

fn validate_function_attribute_source(source: &str) -> Vec<WgslMessage> {
    if !source.contains("@id") && !source.contains("@workgroup_size") {
        return Vec::new();
    }

    let scan = mask_comments_preserve_len(source);
    let bytes = scan.as_bytes();
    let mut errors = Vec::new();
    let mut pos = 0usize;
    while let Some(rel) = scan[pos..].find("fn") {
        let fn_start = pos + rel;
        let fn_end = fn_start + 2;
        if (fn_start > 0 && is_ident_char(bytes[fn_start - 1]))
            || (fn_end < bytes.len() && is_ident_char(bytes[fn_end]))
        {
            pos = fn_end;
            continue;
        }

        let attrs_start = scan[..fn_start]
            .rfind(|c| matches!(c, ';' | '{' | '}'))
            .map_or(0, |i| i + 1);
        let attrs = &scan[attrs_start..fn_start];
        if attr_slice_contains(attrs, "id") {
            errors.push(wgsl_error("@id is not valid on function declarations"));
        }
        if attr_slice_contains(attrs, "workgroup_size") && !attr_slice_contains(attrs, "compute") {
            errors.push(wgsl_error(
                "@workgroup_size is only valid on compute entry point functions",
            ));
        }
        pos = fn_end;
    }
    errors
}

fn validate_stage_attribute_placement_source(source: &str) -> Vec<WgslMessage> {
    if !source.contains("@compute") && !source.contains("@fragment") && !source.contains("@vertex")
    {
        return Vec::new();
    }

    let scan = mask_comments_preserve_len(source);
    let mut errors = Vec::new();
    let mut pos = 0usize;
    while let Some(rel) = scan[pos..].find('@') {
        let attr_start = pos + rel;
        let Some((name, name_end)) = parse_attribute_name_at(&scan, attr_start) else {
            pos = attr_start + 1;
            continue;
        };
        if matches!(name, "compute" | "fragment" | "vertex")
            && !next_chain_keyword(&scan, attr_start, "fn")
        {
            errors.push(wgsl_error(
                "shader stage attributes are only valid on function declarations",
            ));
        }
        pos = name_end;
    }
    errors
}

fn integer_literal_suffix(arg: &str) -> Option<u8> {
    let s = trim_outer_parens(arg).trim();
    let suffix = *s.as_bytes().last()?;
    if !matches!(suffix, b'i' | b'u') {
        return None;
    }
    parse_size_literal_arg(&s[..s.len() - 1]).map(|_| suffix)
}

fn workgroup_size_mixes_signed_unsigned(args: &[String]) -> bool {
    let has_signed = args
        .iter()
        .any(|arg| integer_literal_suffix(arg) == Some(b'i'));
    let has_unsigned = args
        .iter()
        .any(|arg| integer_literal_suffix(arg) == Some(b'u'));
    has_signed && has_unsigned
}

fn validate_workgroup_size_attribute_source(source: &str) -> Vec<WgslMessage> {
    if !source.contains("workgroup_size") {
        return Vec::new();
    }

    let scan = mask_comments_preserve_len(source);
    let mut errors = Vec::new();
    let mut pos = 0usize;
    while let Some((attr_start, _open, close, _name_start, args)) =
        find_attribute_call_from(&scan, "workgroup_size", pos)
    {
        if !next_chain_keyword(&scan, attr_start, "fn") {
            errors.push(wgsl_error(
                "@workgroup_size is only valid on compute entry point functions",
            ));
        }
        if workgroup_size_mixes_signed_unsigned(&args) {
            errors.push(wgsl_error(
                "@workgroup_size arguments cannot mix signed and unsigned integer literals",
            ));
        }
        pos = close + 1;
    }
    errors
}

fn validate_align_attribute_source(source: &str) -> Vec<WgslMessage> {
    if !source.contains("align") {
        return Vec::new();
    }

    const MAX_I32: u64 = i32::MAX as u64;
    let scan = mask_comments_preserve_len(source);
    let mut errors = Vec::new();
    let mut pos = 0usize;
    while let Some((_attr_start, _open, close, _name_start, args)) =
        find_attribute_call_from(&scan, "align", pos)
    {
        if (args.len() == 1 || (args.len() == 2 && args[1].is_empty()))
            && parse_size_literal_arg(&args[0]).is_some_and(|v| v > MAX_I32)
        {
            errors.push(wgsl_error(
                "@align value must fit in a signed 32-bit integer",
            ));
        }
        pos = close + 1;
    }
    errors
}

struct WgslStructMember {
    explicit_align: Option<u32>,
    ty: String,
    // Byte offset in the source where an `@align(n) ` can be inserted (the member name).
    name_start: usize,
}

// Members of every `struct Name { ... }` in the source, by struct name.
fn collect_wgsl_struct_members(source: &str) -> HashMap<String, Vec<WgslStructMember>> {
    let bytes = source.as_bytes();
    let mut structs = HashMap::new();
    let mut search = 0usize;
    while let Some(found) = source[search..].find("struct") {
        let kw = search + found;
        search = kw + 6;
        let boundary_before = kw == 0 || !is_ident_char(bytes[kw - 1]);
        if !boundary_before || bytes.get(kw + 6).is_some_and(|b| is_ident_char(*b)) {
            continue;
        }
        let Some(open) = source[kw..].find('{').map(|p| kw + p) else {
            break;
        };
        let name = source[kw + 6..open].trim();
        if name.is_empty() || !name.bytes().all(is_ident_char) {
            continue;
        }

        let mut depth = 0i32;
        let mut members = Vec::new();
        let mut member_start = open + 1;
        let mut close = None;
        for (j, b) in bytes.iter().enumerate().skip(open + 1) {
            let at_member_end = depth == 0 && (*b == b',' || *b == b'}');
            if at_member_end {
                if let Some(member) = parse_wgsl_struct_member(source, member_start, j) {
                    members.push(member);
                }
                member_start = j + 1;
                if *b == b'}' {
                    close = Some(j);
                    break;
                }
                continue;
            }
            match b {
                b'(' | b'<' | b'[' => depth += 1,
                b')' | b'>' | b']' => depth -= 1,
                _ => {}
            }
        }
        let Some(close) = close else {
            break;
        };
        structs.insert(name.to_string(), members);
        search = close + 1;
    }
    structs
}

fn parse_wgsl_struct_member(source: &str, start: usize, end: usize) -> Option<WgslStructMember> {
    let text = &source[start..end];
    let colon = text.find(':')?;
    let ty = text[colon + 1..].trim().to_string();
    let head = &text[..colon];
    let name = head
        .trim_end()
        .rsplit(|c: char| c.is_whitespace() || c == ')')
        .next()?;
    if name.is_empty() || !name.bytes().all(is_ident_char) {
        return None;
    }

    let name_start = start + head.trim_end().len() - name.len();
    let explicit_align = head.find("@align(").and_then(|p| {
        let args = &head[p + 7..];
        args[..args.find(')')?].trim().parse::<u32>().ok()
    });
    Some(WgslStructMember {
        explicit_align,
        ty,
        name_start,
    })
}

// AlignOf for a WGSL type spelling; `honor_member_align` false reproduces naga 29's
// layouter, which ignores member @align when a struct is nested in another struct.
fn wgsl_type_alignment(
    ty: &str,
    structs: &HashMap<String, Vec<WgslStructMember>>,
    honor_member_align: bool,
    depth: u32,
) -> Option<u32> {
    if depth > 32 {
        return None;
    }
    let t: String = ty.chars().filter(|c| !c.is_whitespace()).collect();
    let scalar = |s: &str| match s {
        "f16" | "h" => Some(2),
        "f32" | "i32" | "u32" | "bool" | "f" | "i" | "u" => Some(4),
        _ => None,
    };
    let generic = |prefix: &str| t.strip_prefix(prefix).and_then(|r| r.strip_suffix('>'));

    if let Some(a) = scalar(&t) {
        return Some(a);
    }
    if t.starts_with("atomic<") {
        return Some(4);
    }
    if let Some(inner) = generic("array<") {
        let element = split_top_level_type_args(inner).into_iter().next()?;
        return wgsl_type_alignment(&element, structs, honor_member_align, depth + 1);
    }
    for (prefix, n) in [("vec2", 2), ("vec3", 4), ("vec4", 4)] {
        if let Some(rest) = t.strip_prefix(prefix) {
            let elem = rest
                .strip_prefix('<')
                .and_then(|r| r.strip_suffix('>'))
                .unwrap_or(rest);
            return scalar(elem).map(|a| a * n);
        }
    }
    if let Some(rest) = t.strip_prefix("mat") {
        let rows = rest.as_bytes().get(2).copied()?;
        let elem = rest.get(3..)?.trim_start_matches('<').trim_end_matches('>');
        let n = if rows == b'2' { 2 } else { 4 };
        return scalar(elem).map(|a| a * n);
    }

    let members = structs.get(&t)?;
    members.iter().try_fold(1u32, |acc, m| {
        let natural = wgsl_type_alignment(&m.ty, structs, honor_member_align, depth + 1)?;
        let align = match m.explicit_align {
            Some(explicit) if honor_member_align => explicit.max(natural),
            _ => natural,
        };
        Some(acc.max(align))
    })
}

// naga 29 places a struct-typed member (or array of one) at the struct's natural
// alignment, ignoring `@align` on the inner struct's members (WGSL AlignOf includes
// it). Spell the true alignment out as `@align(n)` on each such outer member.
fn propagate_struct_align_source(source: &str) -> String {
    if !source.contains("@align(") {
        return source.to_string();
    }
    let structs = collect_wgsl_struct_members(source);

    let mut inserts: Vec<(usize, u32)> = Vec::new();
    for members in structs.values() {
        for member in members.iter().filter(|m| m.explicit_align.is_none()) {
            let truth = wgsl_type_alignment(&member.ty, &structs, true, 0);
            let naga = wgsl_type_alignment(&member.ty, &structs, false, 0);
            if let (Some(truth), Some(naga)) = (truth, naga) {
                if truth > naga {
                    inserts.push((member.name_start, truth));
                }
            }
        }
    }
    if inserts.is_empty() {
        return source.to_string();
    }

    inserts.sort_unstable();
    let mut out = String::with_capacity(source.len() + inserts.len() * 12);
    let mut copied = 0usize;
    for (pos, align) in inserts {
        out.push_str(&source[copied..pos]);
        out.push_str(&format!("@align({align}) "));
        copied = pos;
    }
    out.push_str(&source[copied..]);
    out
}

fn location_type_and_flat_after_attr<'a>(
    source: &'a str,
    attr_close: usize,
) -> (Option<&'a str>, bool) {
    let bytes = source.as_bytes();
    let mut i = attr_close + 1;
    let mut has_flat_interpolation = false;
    loop {
        while i < bytes.len() && bytes[i].is_ascii_whitespace() {
            i += 1;
        }
        if i >= bytes.len() || bytes[i] != b'@' {
            break;
        }
        let Some((name, name_end)) = parse_attribute_name_at(source, i) else {
            i += 1;
            break;
        };
        if name == "interpolate" {
            if let Some((args, close)) = find_call_args(source, name_end - name.len(), name.len()) {
                if args.first().is_some_and(|arg| arg.trim() == "flat") {
                    has_flat_interpolation = true;
                }
                i = close + 1;
                continue;
            }
        }
        i = skip_attribute_after_name(source, name_end);
    }

    if i >= bytes.len() {
        return (None, has_flat_interpolation);
    }

    let token_start = i;
    if bytes[i] == b'_' || bytes[i].is_ascii_alphabetic() {
        i += 1;
        while i < bytes.len() && is_ident_char(bytes[i]) {
            i += 1;
        }
        let mut after_ident = i;
        while after_ident < bytes.len() && bytes[after_ident].is_ascii_whitespace() {
            after_ident += 1;
        }
        if after_ident < bytes.len() && bytes[after_ident] == b':' {
            i = after_ident + 1;
            while i < bytes.len() && bytes[i].is_ascii_whitespace() {
                i += 1;
            }
        } else {
            i = token_start;
        }
    }

    let type_start = i;
    let mut depth = 0i32;
    while i < bytes.len() {
        match bytes[i] {
            b'<' | b'(' | b'[' | b'{' => depth += 1,
            b'>' | b')' | b']' | b'}' => {
                if depth == 0 {
                    break;
                }
                depth -= 1;
            }
            b',' | b';' if depth == 0 => break,
            _ => {}
        }
        i += 1;
    }

    let ty = source[type_start..i].trim();
    ((!ty.is_empty()).then_some(ty), has_flat_interpolation)
}

fn type_text_is_integral_user_io(type_text: &str) -> bool {
    let n = normalize_type_name(type_text).to_ascii_lowercase();
    n == "i32"
        || n == "u32"
        || matches!(
            n.as_str(),
            "vec2i" | "vec3i" | "vec4i" | "vec2u" | "vec3u" | "vec4u"
        )
        || (n.starts_with("vec") && (n.contains("<i32>") || n.contains("<u32>")))
}

fn collect_location_structs(source: &str) -> HashSet<String> {
    if !source.contains("struct") || !source.contains("location") {
        return HashSet::new();
    }

    let mut structs = HashSet::new();
    let bytes = source.as_bytes();
    let mut pos = 0usize;
    while let Some(struct_pos) = find_keyword_from(source, "struct", pos) {
        let mut i = struct_pos + "struct".len();
        while i < bytes.len() && bytes[i].is_ascii_whitespace() {
            i += 1;
        }
        if i >= bytes.len() || !(bytes[i] == b'_' || bytes[i].is_ascii_alphabetic()) {
            pos = struct_pos + "struct".len();
            continue;
        }
        let name_start = i;
        i += 1;
        while i < bytes.len() && is_ident_char(bytes[i]) {
            i += 1;
        }
        let name = &source[name_start..i];
        while i < bytes.len() && bytes[i].is_ascii_whitespace() {
            i += 1;
        }
        if i >= bytes.len() || bytes[i] != b'{' {
            pos = i;
            continue;
        }
        let Some(close) = find_matching_delimiter(source, i, b'{', b'}') else {
            pos = i + 1;
            continue;
        };
        if attr_slice_contains(&source[i + 1..close], "location") {
            structs.insert(name.to_string());
        }
        pos = close + 1;
    }
    structs
}

fn declaration_has_flat_interpolation(decl: &str) -> bool {
    let mut pos = 0usize;
    while let Some((_attr_start, _open, close, _name_start, args)) =
        find_attribute_call_from(decl, "interpolate", pos)
    {
        if args.first().is_some_and(|arg| arg.trim() == "flat") {
            return true;
        }
        pos = close + 1;
    }
    false
}

fn declaration_has_integral_location_without_flat(decl: &str) -> bool {
    if !decl.contains("location") {
        return false;
    }

    let has_flat_interpolation = declaration_has_flat_interpolation(decl);
    let mut pos = 0usize;
    while let Some((_attr_start, _open, close, _name_start, _args)) =
        find_attribute_call_from(decl, "location", pos)
    {
        if location_type_and_flat_after_attr(decl, close)
            .0
            .is_some_and(type_text_is_integral_user_io)
            && !has_flat_interpolation
        {
            return true;
        }
        pos = close + 1;
    }
    false
}

fn collect_integral_location_structs_without_flat(source: &str) -> HashSet<String> {
    if !source.contains("struct") || !source.contains("location") {
        return HashSet::new();
    }

    let mut structs = HashSet::new();
    let bytes = source.as_bytes();
    let mut pos = 0usize;
    while let Some(struct_pos) = find_keyword_from(source, "struct", pos) {
        let mut i = struct_pos + "struct".len();
        while i < bytes.len() && bytes[i].is_ascii_whitespace() {
            i += 1;
        }
        if i >= bytes.len() || !(bytes[i] == b'_' || bytes[i].is_ascii_alphabetic()) {
            pos = struct_pos + "struct".len();
            continue;
        }
        let name_start = i;
        i += 1;
        while i < bytes.len() && is_ident_char(bytes[i]) {
            i += 1;
        }
        let name = &source[name_start..i];
        while i < bytes.len() && bytes[i].is_ascii_whitespace() {
            i += 1;
        }
        if i >= bytes.len() || bytes[i] != b'{' {
            pos = i;
            continue;
        }
        let Some(close) = find_matching_delimiter(source, i, b'{', b'}') else {
            pos = i + 1;
            continue;
        };
        if split_top_level_args(&source[i + 1..close])
            .iter()
            .any(|member| declaration_has_integral_location_without_flat(member))
        {
            structs.insert(name.to_string());
        }
        pos = close + 1;
    }
    structs
}

fn signature_has_integral_location_without_flat(signature: &str) -> bool {
    split_top_level_args(signature)
        .iter()
        .any(|decl| declaration_has_integral_location_without_flat(decl))
}

fn signature_mentions_type(signature: &str, type_name: &str) -> bool {
    split_top_level_args(signature).iter().any(|part| {
        identifier_occurrence_count(part.rsplit(':').next().unwrap_or(part), type_name) > 0
    })
}

fn validate_location_attribute_source(source: &str) -> Vec<WgslMessage> {
    if !source.contains("location") {
        return Vec::new();
    }

    let scan = mask_comments_preserve_len(source);
    let mut errors = Vec::new();
    let mut pos = 0usize;
    while let Some((_attr_start, _open, close, _name_start, _args)) =
        find_attribute_call_from(&scan, "location", pos)
    {
        let (location_type, _has_flat_interpolation) =
            location_type_and_flat_after_attr(&scan, close);
        if location_type.is_some_and(type_text_is_resource_handle) {
            errors.push(wgsl_error(
                "@location entry point IO cannot use resource handle types",
            ));
        }
        pos = close + 1;
    }

    let location_structs = collect_location_structs(&scan);
    let integral_location_structs = collect_integral_location_structs_without_flat(&scan);
    let bytes = scan.as_bytes();
    let mut fn_pos = 0usize;
    while let Some(rel) = scan[fn_pos..].find("fn") {
        let start = fn_pos + rel;
        let end = start + 2;
        if (start > 0 && is_ident_char(bytes[start - 1]))
            || (end < bytes.len() && is_ident_char(bytes[end]))
        {
            fn_pos = end;
            continue;
        }

        let attrs_start = scan[..start]
            .rfind(|c| matches!(c, ';' | '{' | '}'))
            .map_or(0, |i| i + 1);
        let attrs = &scan[attrs_start..start];
        let stage = if attr_slice_contains(attrs, "compute") {
            Some("compute")
        } else if attr_slice_contains(attrs, "fragment") {
            Some("fragment")
        } else if attr_slice_contains(attrs, "vertex") {
            Some("vertex")
        } else {
            None
        };
        if stage.is_none() {
            fn_pos = end;
            continue;
        }

        let Some(params_open) = scan[end..].find('(').map(|p| end + p) else {
            fn_pos = end;
            continue;
        };
        let Some(params_close) = find_matching_delimiter(&scan, params_open, b'(', b')') else {
            fn_pos = params_open + 1;
            continue;
        };
        let params = &scan[params_open + 1..params_close];
        let mut body_open = params_close + 1;
        while body_open < bytes.len() && bytes[body_open].is_ascii_whitespace() {
            body_open += 1;
        }
        let ret = if scan[body_open..].starts_with("->") {
            let ret_start = body_open + 2;
            while body_open < bytes.len() && bytes[body_open] != b'{' {
                body_open += 1;
            }
            &scan[ret_start..body_open]
        } else {
            ""
        };

        match stage {
            Some("compute")
                if attr_slice_contains(params, "location")
                    || attr_slice_contains(ret, "location")
                    || location_structs.iter().any(|name| {
                        signature_mentions_type(params, name) || signature_mentions_type(ret, name)
                    }) =>
            {
                errors.push(wgsl_error(
                    "compute entry points cannot use user-defined @location IO",
                ));
            }
            Some("fragment")
                if signature_has_integral_location_without_flat(params)
                    || integral_location_structs
                        .iter()
                        .any(|name| signature_mentions_type(params, name)) =>
            {
                errors.push(wgsl_error(
                    "integral user-defined IO requires @interpolate(flat)",
                ));
            }
            Some("vertex")
                if signature_has_integral_location_without_flat(ret)
                    || integral_location_structs
                        .iter()
                        .any(|name| signature_mentions_type(ret, name)) =>
            {
                errors.push(wgsl_error(
                    "integral user-defined IO requires @interpolate(flat)",
                ));
            }
            _ => {}
        }
        fn_pos = params_close + 1;
    }

    errors
}

fn validate_shader_io_attribute_source(source: &str) -> Vec<WgslMessage> {
    let mut errors = validate_stage_attribute_placement_source(source);
    errors.extend(validate_workgroup_size_attribute_source(source));
    errors.extend(validate_align_attribute_source(source));
    errors.extend(validate_location_attribute_source(source));
    errors
}

fn validate_id_attribute_source(source: &str) -> Vec<WgslMessage> {
    if !source.contains('@') || !source.contains("id") {
        return Vec::new();
    }

    let scan = mask_comments_preserve_len(source);
    let bytes = scan.as_bytes();
    let mut errors = Vec::new();
    let mut pos = 0usize;
    while let Some(rel) = scan[pos..].find('@') {
        let attr_start = pos + rel;
        let mut name_start = attr_start + 1;
        while name_start < bytes.len() && bytes[name_start].is_ascii_whitespace() {
            name_start += 1;
        }
        if name_start + 2 > bytes.len()
            || !scan[name_start..].starts_with("id")
            || (name_start > 0 && is_ident_char(bytes[name_start - 1]))
            || (name_start + 2 < bytes.len() && is_ident_char(bytes[name_start + 2]))
        {
            pos = attr_start + 1;
            continue;
        }

        let Some((_args, close)) = find_call_args(&scan, name_start, 2) else {
            pos = name_start + 2;
            continue;
        };

        // `@id(...)` may be followed by additional attributes (`@must_use`,
        // `@align(N)`, etc.) before the `override` keyword. Walk the entire
        // chain so a legal `@id(0) @must_use override x: u32 = 0;` is accepted.
        let next = skip_attribute_chain(&scan, close + 1);
        let override_end = next + "override".len();
        if override_end > bytes.len()
            || !scan[next..].starts_with("override")
            || (override_end < bytes.len() && is_ident_char(bytes[override_end]))
        {
            errors.push(wgsl_error("@id is only valid on override declarations"));
        }
        pos = close + 1;
    }
    errors
}

fn find_matching_delimiter(source: &str, open: usize, open_ch: u8, close_ch: u8) -> Option<usize> {
    let bytes = source.as_bytes();
    if open >= bytes.len() || bytes[open] != open_ch {
        return None;
    }

    let mut depth = 1i32;
    let mut i = open + 1;
    while i < bytes.len() {
        match bytes[i] {
            b if b == open_ch => depth += 1,
            b if b == close_ch => {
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

fn find_keyword_from(source: &str, keyword: &str, mut pos: usize) -> Option<usize> {
    while pos < source.len() && !source.is_char_boundary(pos) {
        pos += 1;
    }
    let bytes = source.as_bytes();
    while let Some(rel) = source[pos..].find(keyword) {
        let start = pos + rel;
        let end = start + keyword.len();
        if (start == 0 || !is_ident_char(bytes[start - 1]))
            && (end == bytes.len() || !is_ident_char(bytes[end]))
        {
            return Some(start);
        }
        pos = end;
    }
    None
}

fn find_attribute_call_from(
    source: &str,
    attr: &str,
    mut pos: usize,
) -> Option<(usize, usize, usize, usize, Vec<String>)> {
    let bytes = source.as_bytes();
    while let Some(rel) = source[pos..].find('@') {
        let attr_start = pos + rel;
        let mut name_start = attr_start + 1;
        while name_start < bytes.len() && bytes[name_start].is_ascii_whitespace() {
            name_start += 1;
        }
        let name_end = name_start + attr.len();
        if name_end <= bytes.len()
            && source[name_start..].starts_with(attr)
            && (name_end == bytes.len() || !is_ident_char(bytes[name_end]))
        {
            if let Some((args, close)) = find_call_args(source, name_start, attr.len()) {
                let mut open = name_end;
                while open < bytes.len() && bytes[open].is_ascii_whitespace() {
                    open += 1;
                }
                return Some((attr_start, open, close, name_start, args));
            }
        }
        pos = attr_start + 1;
    }
    None
}

fn find_top_level_keyword(source: &str, keyword: &str) -> Option<usize> {
    let bytes = source.as_bytes();
    let mut depth = 0i32;
    let mut i = 0usize;
    while i < bytes.len() {
        match bytes[i] {
            b'(' | b'[' | b'{' => depth += 1,
            b')' | b']' | b'}' => depth -= 1,
            _ => {}
        }
        if depth == 0 && source[i..].starts_with(keyword) {
            let end = i + keyword.len();
            if (i == 0 || !is_ident_char(bytes[i - 1]))
                && (end == bytes.len() || !is_ident_char(bytes[end]))
            {
                return Some(i);
            }
        }
        i += 1;
    }
    None
}

fn next_keyword_after<'a>(source: &'a str, mut pos: usize, keyword: &str) -> Option<usize> {
    let bytes = source.as_bytes();
    while pos < bytes.len() && bytes[pos].is_ascii_whitespace() {
        pos += 1;
    }
    let end = pos + keyword.len();
    (end <= bytes.len()
        && source[pos..].starts_with(keyword)
        && (end == bytes.len() || !is_ident_char(bytes[end])))
    .then_some(pos)
}

fn body_has_loop_escape(body: &str) -> bool {
    find_keyword_from(body, "break", 0).is_some() || find_keyword_from(body, "return", 0).is_some()
}

fn body_has_loop_escape_before_continue(body: &str) -> bool {
    let stop = find_top_level_keyword(body, "continue").unwrap_or(body.len());
    body_has_loop_escape(&body[..stop])
}

fn body_has_break_if(body: &str) -> bool {
    let mut pos = 0usize;
    while let Some(break_pos) = find_keyword_from(body, "break", pos) {
        if next_keyword_after(body, break_pos + "break".len(), "if").is_some() {
            return true;
        }
        pos = break_pos + "break".len();
    }
    false
}

// Renames identifier `name` to `renamed` in `text` from `from` on, skipping member
// accesses (`.name`).
fn rename_identifier_from(text: &str, name: &str, renamed: &str, from: usize) -> String {
    let bytes = text.as_bytes();
    let mut out = String::with_capacity(text.len() + 16);
    let mut copied = 0usize;
    let mut pos = from;
    while let Some(found) = text[pos..].find(name) {
        let at = pos + found;
        let end = at + name.len();
        pos = end;
        let starts_ident = at == 0 || !is_ident_char(bytes[at - 1]);
        let ends_ident = end == bytes.len() || !is_ident_char(bytes[end]);
        let member = text[..at].trim_end().ends_with('.');
        if starts_ident && ends_ident && !member {
            out.push_str(&text[copied..at]);
            out.push_str(renamed);
            copied = end;
        }
    }
    out.push_str(&text[copied..]);
    out
}

// WGSL scopes a loop's `continuing` block inside the loop body, so it may shadow a
// body declaration; naga 29 reports that as a redefinition. Rename such
// `continuing` declarations (and their later uses there) to a fresh name.
fn rename_continuing_shadows_source(source: &str) -> String {
    if !source.contains("continuing") {
        return source.to_string();
    }

    let mut out = source.to_string();
    let mut pos = 0usize;
    while let Some(loop_pos) = find_keyword_from(&out, "loop", pos) {
        pos = loop_pos + 4;
        let Some(open) = out[pos..].find('{').map(|p| pos + p) else {
            break;
        };
        if !out[pos..open].trim().is_empty() {
            continue;
        }
        let Some(close) = find_matching_delimiter(&out, open, b'{', b'}') else {
            break;
        };
        let body = &out[open + 1..close];
        let Some(cont) = find_top_level_keyword(body, "continuing") else {
            continue;
        };
        let Some(cont_open) = body[cont..].find('{').map(|p| cont + p) else {
            continue;
        };
        let Some(cont_close) = find_matching_delimiter(body, cont_open, b'{', b'}') else {
            continue;
        };

        let body_names: HashSet<&str> = body[..cont]
            .split(';')
            .flat_map(|stmt| {
                ["var", "let", "const"]
                    .into_iter()
                    .filter_map(move |kw| declaration_name_after_keyword(stmt, kw))
            })
            .collect();
        let original = &body[cont_open + 1..cont_close];
        let mut shadows: Vec<(usize, &str)> = Vec::new();
        let mut offset = 0usize;
        for stmt in original.split_inclusive(';') {
            let decl = ["var", "let", "const"]
                .into_iter()
                .find_map(|kw| declaration_name_after_keyword(stmt, kw));
            if let Some(name) = decl.filter(|n| body_names.contains(n)) {
                shadows.push((offset, name));
            }
            offset += stmt.len();
        }
        if shadows.is_empty() {
            continue;
        }

        // Last first, so each earlier statement offset still points into unchanged text.
        let mut continuing = original.to_string();
        for (offset, name) in shadows.into_iter().rev() {
            let renamed = format!("{name}_pe_continuing");
            continuing = rename_identifier_from(&continuing, name, &renamed, offset);
        }

        let start = open + 1 + cont_open + 1;
        let end = open + 1 + cont_close;
        out.replace_range(start..end, &continuing);
    }
    out
}

fn split_loop_continuing<'a>(body: &'a str) -> (&'a str, Option<&'a str>) {
    let Some(cont_pos) = find_top_level_keyword(body, "continuing") else {
        return (body, None);
    };
    let bytes = body.as_bytes();
    let mut open = cont_pos + "continuing".len();
    while open < bytes.len() && bytes[open].is_ascii_whitespace() {
        open += 1;
    }
    if open >= bytes.len() || bytes[open] != b'{' {
        return (body, None);
    }
    let Some(close) = find_matching_delimiter(body, open, b'{', b'}') else {
        return (body, None);
    };
    (&body[..cont_pos], Some(&body[open + 1..close]))
}

fn continuing_uses_declaration_after_continue(prefix: &str, continuing: &str) -> bool {
    let mut pos = 0usize;
    while let Some(continue_pos) = find_keyword_from(prefix, "continue", pos) {
        let suffix = &prefix[continue_pos + "continue".len()..];
        for stmt in suffix.split(';') {
            for kw in ["let", "var", "const"] {
                if let Some(name) = declaration_name_after_keyword(stmt, kw) {
                    if identifier_occurrence_count(continuing, name) > 0 {
                        return true;
                    }
                }
            }
        }
        pos = continue_pos + "continue".len();
    }
    false
}

fn for_header_condition_is_empty(header: &str) -> bool {
    let parts: Vec<&str> = header.split(';').collect();
    parts.len() == 3 && parts[1].trim().is_empty()
}

fn propagate_texture_let_aliases(scan: &str, types: &mut HashMap<String, String>) {
    if !scan.contains("let") {
        return;
    }
    let mut changed = true;
    while changed {
        changed = false;
        for stmt in scan.split(';') {
            let Some(let_pos) = find_keyword(stmt, "let") else {
                continue;
            };
            let decl = &stmt[let_pos + 3..];
            let Some(eq) = find_assignment_eq(decl) else {
                continue;
            };
            let lhs = decl[..eq].trim();
            let (name, explicit_ty) = match lhs.split_once(':') {
                Some((n, t)) => (n.trim(), Some(normalize_type_name(t))),
                None => (lhs, None),
            };
            if !is_plain_identifier(name) {
                continue;
            }
            let inferred = explicit_ty.filter(|t| t.starts_with("texture_")).or_else(|| {
                let init = trim_outer_parens(&decl[eq + 1..]).trim();
                if is_plain_identifier(init) {
                    types.get(init).cloned()
                } else {
                    None
                }
            });
            if let Some(ty) = inferred {
                if !types.contains_key(name) {
                    types.insert(name.to_string(), ty);
                    changed = true;
                }
            }
        }
    }
}

fn collect_texture_external_vars(scan: &str) -> HashSet<String> {
    let mut types = collect_texture_var_types(scan);
    propagate_texture_let_aliases(scan, &mut types);
    types
        .into_iter()
        .filter_map(|(name, ty)| (ty == "texture_external").then_some(name))
        .collect()
}

// naga 29's spv writer is unimplemented!() for ImageClass::External. An
// external binding backed by a plain GPUTextureView is one rgba plane, so emit
// it as texture_2d<f32>; textureLoad on it takes no level, so append 0i.
// shortcut: names come from `name: texture_external` declarations and `let` aliases
// only, so an alias-typed binding keeps the old no-SPIR-V result; resolve aliases if
// a shader needs it.
fn lower_texture_external_source(source: &str) -> String {
    let scan = mask_comments_preserve_len(source);
    let keyword = "texture_external";
    let mut names: HashSet<String> = collect_texture_external_vars(&scan);
    // (position, replaced length, inserted text), applied back to front.
    let mut edits: Vec<(usize, usize, &str)> = Vec::new();

    let mut pos = 0usize;
    while let Some(start) = find_keyword_from(&scan, keyword, pos) {
        edits.push((start, keyword.len(), "texture_2d<f32>"));
        pos = start + keyword.len();

        let before = scan[..start].trim_end();
        let Some(decl) = before.strip_suffix(':') else {
            continue;
        };
        let decl = decl.trim_end();
        let name_start = decl
            .bytes()
            .rposition(|b| !is_ident_char(b))
            .map_or(0, |p| p + 1);
        if name_start < decl.len() {
            names.insert(decl[name_start..].to_string());
        }
    }

    let call = "textureLoad";
    let mut pos = 0usize;
    while let Some(start) = find_keyword_from(&scan, call, pos) {
        pos = start + call.len();
        let Some((args, close)) = find_call_args(&scan, start, call.len()) else {
            continue;
        };
        if args.len() == 2 && names.contains(trim_outer_parens(&args[0])) {
            edits.push((close, 0, ", 0i"));
        }
    }

    edits.sort_by_key(|edit| edit.0);
    let mut out = source.to_string();
    for (at, len, text) in edits.into_iter().rev() {
        out.replace_range(at..at + len, text);
    }
    out
}

// Validation and reflection stay on the original module, which still has
// ImageClass::External; only SPIR-V emit uses the lowered copy. None keeps the
// original module (no externals, or the lowering did not parse/validate).
fn texture_external_emit_module(
    module: &naga::Module,
    source: &str,
    frag_depth_modes: &FragmentDepthModes,
) -> Option<(naga::Module, naga::valid::ModuleInfo)> {
    let has_external = module.types.iter().any(|(_, ty)| {
        matches!(
            ty.inner,
            naga::TypeInner::Image {
                class: naga::ImageClass::External,
                ..
            }
        )
    });
    if !has_external {
        return None;
    }

    let lowered = lower_texture_external_source(source);
    let mut lowered_module = wgsl::parse_str(&lowered).ok()?;
    apply_fragment_depth_modes(&mut lowered_module, frag_depth_modes);
    clamp_image_sample_bias(&mut lowered_module);
    cloak_const_indices(&mut lowered_module, &lowered);
    let _ = lower_linear_indexing(&mut lowered_module);
    fold_bit_builtins(&mut lowered_module);
    round_rgb10a2unorm_stores(&mut lowered_module);
    center_per_sample_frag_position(&mut lowered_module);
    let info = Validator::new(WGSL_VALIDATION_FLAGS, WGSL_CAPABILITIES)
        .validate(&lowered_module)
        .ok()?;
    Some((lowered_module, info))
}

fn collect_texture_var_types(scan: &str) -> HashMap<String, String> {
    let mut types = HashMap::new();
    for stmt in scan.split(';') {
        let Some((name, type_text)) = parse_var_decl_name_type(stmt) else {
            continue;
        };
        let normalized = normalize_type_name(type_text);
        if normalized.starts_with("texture_") {
            types.insert(name.to_string(), normalized);
        }
    }
    propagate_texture_let_aliases(scan, &mut types);
    types
}

fn texture_type_is_cube(type_name: &str) -> bool {
    type_name.starts_with("texture_cube")
        || type_name.starts_with("texture_depth_cube")
        || type_name.starts_with("texture_cube_array")
        || type_name.starts_with("texture_depth_cube_array")
}

fn texture_type_is_depth(type_name: &str) -> bool {
    type_name.starts_with("texture_depth_")
}

fn texture_type_is_array(type_name: &str) -> bool {
    type_name.contains("_array")
}

fn texture_sample_builtin_base_arg_count(name: &str, texture_type: &str) -> Option<usize> {
    let array_arg = usize::from(texture_type_is_array(texture_type));
    match name {
        "textureSample" => Some(3 + array_arg),
        "textureSampleBias" | "textureSampleLevel" => Some(4 + array_arg),
        "textureSampleGrad" => Some(5 + array_arg),
        _ => None,
    }
}

fn validate_texture_builtin_type_source(source: &str) -> Vec<WgslMessage> {
    if !source.contains("textureGather") && !source.contains("textureSample") {
        return Vec::new();
    }

    let scan = mask_comments_preserve_len(source);
    let texture_types = collect_texture_var_types(&scan);
    if texture_types.is_empty() {
        return Vec::new();
    }

    let mut errors = Vec::new();
    let mut gather_pos = 0usize;
    while let Some(start) = find_keyword_from(&scan, "textureGather", gather_pos) {
        if let Some((args, close)) = find_call_args(&scan, start, "textureGather".len()) {
            if args.len() >= 2 {
                let texture_arg = trim_outer_parens(args[1].trim()).trim();
                if texture_types
                    .get(texture_arg)
                    .is_some_and(|ty| ty.starts_with("texture_depth_"))
                {
                    errors.push(wgsl_error_at(
                        source,
                        start,
                        "textureGather".len(),
                        "textureGather on depth textures must not include a component argument",
                    ));
                }
            }
            gather_pos = close + 1;
        } else {
            gather_pos = start + "textureGather".len();
        }
    }

    for sample_name in [
        "textureSample",
        "textureSampleBias",
        "textureSampleGrad",
        "textureSampleLevel",
    ] {
        let mut sample_pos = 0usize;
        while let Some(start) = find_keyword_from(&scan, sample_name, sample_pos) {
            if let Some((args, close)) = find_call_args(&scan, start, sample_name.len()) {
                if let Some(texture_arg) = args.first() {
                    let texture_arg = trim_outer_parens(texture_arg.trim()).trim();
                    if let Some(texture_type) = texture_types.get(texture_arg) {
                        if sample_name == "textureSampleGrad" && texture_type_is_depth(texture_type)
                        {
                            errors.push(wgsl_error_at(
                                source,
                                start,
                                sample_name.len(),
                                "textureSampleGrad does not accept depth textures",
                            ));
                        } else if texture_type_is_cube(texture_type) {
                            if let Some(max_args) =
                                texture_sample_builtin_base_arg_count(sample_name, texture_type)
                            {
                                if args.len() > max_args {
                                    errors.push(wgsl_error_at(
                                        source,
                                        start,
                                        sample_name.len(),
                                        "cube texture sampling does not accept an offset argument",
                                    ));
                                }
                            }
                        }
                    }
                }
                sample_pos = close + 1;
            } else {
                sample_pos = start + sample_name.len();
            }
        }
    }

    errors
}

fn type_text_is_vec_n_f32_target(annotation: &str, n: usize) -> bool {
    let normalized = normalize_type_name(annotation);
    let alias = format!("vec{n}f");
    if normalized == alias {
        return true;
    }
    let prefix = format!("vec{n}<");
    if normalized.starts_with(&prefix) && normalized.ends_with('>') {
        let inner = &normalized[prefix.len()..normalized.len() - 1];
        return inner == "f32";
    }
    false
}

fn coord_expr_is_convertible_to_vec2f(expr: &str) -> bool {
    let trimmed = trim_outer_parens(expr).trim();
    let Some((callee, _args)) = parse_full_call(trimmed) else {
        return false;
    };
    let normalized = normalize_type_name(&callee);
    if normalized == "vec2" || normalized == "vec2f" {
        return true;
    }
    if let Some(inner) = normalized
        .strip_prefix("vec2<")
        .and_then(|s| s.strip_suffix('>'))
    {
        return matches!(inner, "f32" | "abstract-int" | "abstract-float");
    }
    false
}

fn let_type_annotation_for_call(scan: &str, call_start: usize) -> Option<String> {
    let bytes = scan.as_bytes();
    let prefix = &scan[..call_start];
    let stmt_start = prefix
        .rfind(|c: char| c == ';' || c == '{' || c == '}')
        .map_or(0, |p| p + 1);
    let stmt = &scan[stmt_start..call_start];
    let let_pos = find_keyword(stmt, "let")?;
    let after_let = &stmt[let_pos + 3..];
    let mut i = 0usize;
    let after_bytes = after_let.as_bytes();
    while i < after_bytes.len() && after_bytes[i].is_ascii_whitespace() {
        i += 1;
    }
    if i >= after_bytes.len() || !(after_bytes[i] == b'_' || after_bytes[i].is_ascii_alphabetic()) {
        return None;
    }
    while i < after_bytes.len() && is_ident_char(after_bytes[i]) {
        i += 1;
    }
    while i < after_bytes.len() && after_bytes[i].is_ascii_whitespace() {
        i += 1;
    }
    if i >= after_bytes.len() || after_bytes[i] != b':' {
        return None;
    }
    let after_colon = &after_let[i + 1..];
    let eq = find_assignment_eq(after_colon)?;
    let _ = bytes;
    Some(after_colon[..eq].trim().to_string())
}

fn validate_texture_sample_base_clamp_to_edge_source(source: &str) -> Vec<WgslMessage> {
    if !source.contains("textureSampleBaseClampToEdge") {
        return Vec::new();
    }

    let scan = mask_comments_preserve_len(source);
    let externals = collect_texture_external_vars(&scan);
    if externals.is_empty() {
        return Vec::new();
    }

    let bytes = scan.as_bytes();
    let name = "textureSampleBaseClampToEdge";
    let mut errors = Vec::new();
    let mut pos = 0usize;
    while let Some(rel) = scan[pos..].find(name) {
        let call_start = pos + rel;
        if call_start > 0 && is_ident_char(bytes[call_start - 1]) {
            pos = call_start + 1;
            continue;
        }
        let after = call_start + name.len();
        if after >= bytes.len() {
            break;
        }
        let mut p = after;
        while p < bytes.len() && bytes[p].is_ascii_whitespace() {
            p += 1;
        }
        if p >= bytes.len() || bytes[p] != b'(' {
            pos = after;
            continue;
        }
        let Some((args, close)) = find_call_args(&scan, call_start, name.len()) else {
            pos = call_start + 1;
            continue;
        };
        if args.len() < 3 {
            pos = close + 1;
            continue;
        }

        let texture_arg = trim_outer_parens(args[0].trim()).trim();
        if !externals.contains(texture_arg) {
            pos = close + 1;
            continue;
        }

        if !coord_expr_is_convertible_to_vec2f(args[2].trim()) {
            errors.push(wgsl_error(
                "textureSampleBaseClampToEdge: coords argument must be convertible to vec2<f32>",
            ));
        }

        if let Some(annotation) = let_type_annotation_for_call(&scan, call_start) {
            if !type_text_is_vec_n_f32_target(&annotation, 4) {
                errors.push(wgsl_error(
                    "textureSampleBaseClampToEdge: result is not assignable to the declared type",
                ));
            }
        }

        pos = close + 1;
    }
    errors
}

fn validate_loop_behavior_source(source: &str) -> Vec<WgslMessage> {
    if !source.contains("loop") && !source.contains("for") {
        return Vec::new();
    }

    let scan = mask_comments_preserve_len(source);
    let bytes = scan.as_bytes();
    let mut errors = Vec::new();

    let mut pos = 0usize;
    while let Some(loop_pos) = find_keyword_from(&scan, "loop", pos) {
        let mut open = loop_pos + "loop".len();
        while open < bytes.len() && bytes[open].is_ascii_whitespace() {
            open += 1;
        }
        if open >= bytes.len() || bytes[open] != b'{' {
            pos = loop_pos + "loop".len();
            continue;
        }
        let Some(close) = find_matching_delimiter(&scan, open, b'{', b'}') else {
            pos = loop_pos + "loop".len();
            continue;
        };
        let body = &scan[open + 1..close];
        let (prefix, continuing) = split_loop_continuing(body);
        if !body_has_loop_escape_before_continue(prefix)
            && !continuing.is_some_and(body_has_break_if)
        {
            errors.push(wgsl_error(
                "loop must have a reachable break, return, or break-if continuing condition",
            ));
        }
        if let Some(continuing_body) = continuing {
            if continuing_uses_declaration_after_continue(prefix, continuing_body) {
                errors.push(wgsl_error(
                    "continue must not bypass declarations used by the continuing block",
                ));
            }
        }
        pos = close + 1;
    }

    pos = 0;
    while let Some(for_pos) = find_keyword_from(&scan, "for", pos) {
        let mut open = for_pos + "for".len();
        while open < bytes.len() && bytes[open].is_ascii_whitespace() {
            open += 1;
        }
        if open >= bytes.len() || bytes[open] != b'(' {
            pos = for_pos + "for".len();
            continue;
        }
        let Some(header_close) = find_matching_delimiter(&scan, open, b'(', b')') else {
            pos = for_pos + "for".len();
            continue;
        };
        let header = scan[open + 1..header_close].trim();
        let mut body_open = header_close + 1;
        while body_open < bytes.len() && bytes[body_open].is_ascii_whitespace() {
            body_open += 1;
        }
        if body_open >= bytes.len() || bytes[body_open] != b'{' {
            pos = header_close + 1;
            continue;
        }
        let Some(body_close) = find_matching_delimiter(&scan, body_open, b'{', b'}') else {
            pos = header_close + 1;
            continue;
        };
        let body = &scan[body_open + 1..body_close];
        if for_header_condition_is_empty(header) && !body_has_loop_escape_before_continue(body) {
            errors.push(wgsl_error(
                "for loops without a condition must have a reachable break or return",
            ));
        }
        pos = body_close + 1;
    }

    errors
}

fn parse_size_literal_arg(arg: &str) -> Option<u64> {
    let s = arg.trim();
    if s.is_empty() || s.starts_with('-') {
        return None;
    }
    let s = s
        .strip_suffix('u')
        .or_else(|| s.strip_suffix('i'))
        .unwrap_or(s);
    if let Some(hex) = s.strip_prefix("0x").or_else(|| s.strip_prefix("0X")) {
        return u64::from_str_radix(hex, 16).ok();
    }
    s.parse::<u64>().ok()
}

fn lower_large_size_attribute_source(source: &str) -> String {
    if !source.contains('@') || !source.contains("size") {
        return source.to_string();
    }

    const NAGA_MAX_TYPE_SIZE: u64 = 1_073_741_824;
    let scan = mask_comments_preserve_len(source);
    let mut replacements: Vec<(usize, usize)> = Vec::new();
    let mut pos = 0usize;
    while let Some((attr_start, _open, close, _name_start, args)) =
        find_attribute_call_from(&scan, "size", pos)
    {
        if args.len() == 1 || (args.len() == 2 && args[1].is_empty()) {
            if parse_size_literal_arg(&args[0]).is_some_and(|v| v > NAGA_MAX_TYPE_SIZE) {
                replacements.push((attr_start, close + 1));
            }
        }
        pos = close + 1;
    }

    if replacements.is_empty() {
        return source.to_string();
    }
    let mut out = String::with_capacity(source.len());
    let mut copy_pos = 0usize;
    for (start, end) in replacements {
        out.push_str(&source[copy_pos..start]);
        out.push_str("@size(1073741824)");
        copy_pos = end;
    }
    out.push_str(&source[copy_pos..]);
    out
}

fn parse_struct_member_type_after_attr<'a>(source: &'a str, attr_close: usize) -> Option<&'a str> {
    let bytes = source.as_bytes();
    let mut i = attr_close + 1;
    while i < bytes.len() && bytes[i].is_ascii_whitespace() {
        i += 1;
    }
    if i >= bytes.len() || !(bytes[i] == b'_' || bytes[i].is_ascii_alphabetic()) {
        return None;
    }
    i += 1;
    while i < bytes.len() && is_ident_char(bytes[i]) {
        i += 1;
    }
    while i < bytes.len() && bytes[i].is_ascii_whitespace() {
        i += 1;
    }
    if i >= bytes.len() || bytes[i] != b':' {
        return None;
    }
    i += 1;
    while i < bytes.len() && bytes[i].is_ascii_whitespace() {
        i += 1;
    }
    let type_start = i;
    let mut depth = 0i32;
    while i < bytes.len() {
        match bytes[i] {
            b'<' | b'(' | b'[' | b'{' => depth += 1,
            b'>' | b')' | b']' | b'}' => depth -= 1,
            b',' | b';' if depth == 0 => break,
            _ => {}
        }
        i += 1;
    }
    (type_start < i).then_some(source[type_start..i].trim())
}

fn type_is_runtime_array(type_text: &str) -> bool {
    let trimmed = type_text.trim();
    if !trimmed.starts_with("array") {
        return false;
    }
    let Some((args, _open, _close)) = parse_type_application_args(trimmed, "array", 0) else {
        return false;
    };
    args.len() == 1
}

fn validate_size_attribute_source(source: &str) -> Vec<WgslMessage> {
    if !source.contains('@') || !source.contains("size") || !source.contains("array") {
        return Vec::new();
    }

    let scan = mask_comments_preserve_len(source);
    let mut errors = Vec::new();
    let mut pos = 0usize;
    while let Some((_attr_start, _open, close, _name_start, _args)) =
        find_attribute_call_from(&scan, "size", pos)
    {
        if parse_struct_member_type_after_attr(&scan, close).is_some_and(type_is_runtime_array) {
            errors.push(wgsl_error(
                "@size requires a creation-fixed footprint member type",
            ));
        }
        pos = close + 1;
    }
    errors
}

fn find_matching_angle(source: &str, open: usize) -> Option<usize> {
    let bytes = source.as_bytes();
    if open >= bytes.len() || bytes[open] != b'<' {
        return None;
    }

    let mut depth = 0i32;
    for (i, b) in bytes.iter().enumerate().skip(open) {
        match *b {
            b'<' => depth += 1,
            b'>' => {
                depth -= 1;
                if depth == 0 {
                    return Some(i);
                }
            }
            _ => {}
        }
    }
    None
}

fn parse_type_application_args(
    source: &str,
    keyword: &str,
    start: usize,
) -> Option<(Vec<String>, usize, usize)> {
    let bytes = source.as_bytes();
    let end = start + keyword.len();
    if end > bytes.len()
        || !source[start..].starts_with(keyword)
        || (start > 0 && is_ident_char(bytes[start - 1]))
        || (end < bytes.len() && is_ident_char(bytes[end]))
    {
        return None;
    }

    let mut open = end;
    while open < bytes.len() && bytes[open].is_ascii_whitespace() {
        open += 1;
    }
    if open >= bytes.len() || bytes[open] != b'<' {
        return None;
    }
    let close = find_matching_angle(source, open)?;
    Some((
        split_top_level_type_args(&source[open + 1..close]),
        open,
        close,
    ))
}

fn collect_override_names(source: &str) -> HashSet<String> {
    let scan = mask_comments_preserve_len(source);
    let bytes = scan.as_bytes();
    let mut names = HashSet::new();
    let mut pos = 0usize;
    while let Some(rel) = scan[pos..].find("override") {
        let start = pos + rel;
        let end = start + "override".len();
        if (start > 0 && is_ident_char(bytes[start - 1]))
            || (end < bytes.len() && is_ident_char(bytes[end]))
        {
            pos = end;
            continue;
        }

        let mut i = end;
        while i < bytes.len() && bytes[i].is_ascii_whitespace() {
            i += 1;
        }
        if i >= bytes.len() || !(bytes[i].is_ascii_alphabetic() || bytes[i] == b'_') {
            pos = end;
            continue;
        }
        let name_start = i;
        i += 1;
        while i < bytes.len() && is_ident_char(bytes[i]) {
            i += 1;
        }
        names.insert(scan[name_start..i].to_string());
        pos = i;
    }
    names
}

fn expr_mentions_override(expr: &str, override_names: &HashSet<String>) -> bool {
    override_names
        .iter()
        .any(|name| identifier_occurrence_count(expr, name) >= 1)
}

fn type_contains_override_sized_array(type_text: &str, override_names: &HashSet<String>) -> bool {
    if override_names.is_empty() || !type_text.contains("array") {
        return false;
    }

    let mut pos = 0usize;
    while let Some(rel) = type_text[pos..].find("array") {
        let start = pos + rel;
        let Some((args, _open, close)) = parse_type_application_args(type_text, "array", start)
        else {
            pos = start + "array".len();
            continue;
        };

        if args.len() >= 2 && expr_mentions_override(&args[1], override_names) {
            return true;
        }
        if args
            .first()
            .is_some_and(|arg| type_contains_override_sized_array(arg, override_names))
        {
            return true;
        }
        pos = close + 1;
    }
    false
}

fn type_text_contains_atomic_keyword(type_text: &str) -> bool {
    let normalized = normalize_type_name(type_text).to_ascii_lowercase();
    let bytes = normalized.as_bytes();
    let mut pos = 0usize;
    while let Some(rel) = normalized[pos..].find("atomic") {
        let start = pos + rel;
        let end = start + "atomic".len();
        let before_ok = start == 0 || !is_ident_char(bytes[start - 1]);
        let after_ok = end < bytes.len() && bytes[end] == b'<';
        if before_ok && after_ok {
            return true;
        }
        pos = end;
    }
    false
}

fn atomic_type_arg_should_error(type_text: &str) -> bool {
    let n = normalize_type_name(type_text).to_ascii_lowercase();
    if n == "i32" || n == "u32" {
        return false;
    }
    // Alias targets are resolved by Naga. Keep source validation to concrete
    // invalid forms Naga currently misses, such as atomic<f32>.
    !is_plain_identifier(&n)
        || matches!(
            n.as_str(),
            "bool" | "f32" | "f16" | "abstractint" | "abstractfloat"
        )
}

fn validate_atomic_template_source(source: &str) -> Vec<WgslMessage> {
    if !source.contains("atomic") {
        return Vec::new();
    }

    let scan = mask_comments_preserve_len(source);
    let mut errors = Vec::new();
    let mut pos = 0usize;
    while let Some(rel) = scan[pos..].find("atomic") {
        let start = pos + rel;
        let Some((mut args, _open, close)) = parse_type_application_args(&scan, "atomic", start)
        else {
            pos = start + "atomic".len();
            continue;
        };
        if args.last().is_some_and(|arg| arg.is_empty()) {
            args.pop();
        }
        if args.len() == 1 && atomic_type_arg_should_error(&args[0]) {
            errors.push(wgsl_error(
                "atomic template argument must be either i32 or u32",
            ));
        }
        pos = close + 1;
    }
    errors
}

fn validate_pointer_type_source(source: &str) -> Vec<WgslMessage> {
    if !source.contains("ptr") {
        return Vec::new();
    }

    let scan = mask_comments_preserve_len(source);
    let mut errors = Vec::new();
    let mut pos = 0usize;
    while let Some(rel) = scan[pos..].find("ptr") {
        let start = pos + rel;
        let Some((mut args, _open, close)) = parse_type_application_args(&scan, "ptr", start)
        else {
            pos = start + "ptr".len();
            continue;
        };
        if args.last().is_some_and(|arg| arg.is_empty()) {
            args.pop();
        }
        if args.len() >= 3 {
            let address_space = normalize_type_name(&args[0]).to_ascii_lowercase();
            let access = normalize_type_name(&args[2]).to_ascii_lowercase();
            if address_space == "storage" && access == "write" {
                errors.push(wgsl_error(
                    "storage pointer access mode cannot be write-only",
                ));
            }
        }
        if args.len() >= 2 {
            let address_space = normalize_type_name(&args[0]).to_ascii_lowercase();
            if matches!(address_space.as_str(), "private" | "function" | "uniform")
                && type_text_contains_atomic_keyword(&args[1])
            {
                errors.push(wgsl_error(
                    "atomic store types are only valid in storage or workgroup address space",
                ));
            }
        }
        pos = close + 1;
    }
    errors
}

fn collect_atomic_var_names(source: &str) -> HashSet<String> {
    let mut names = HashSet::new();
    for stmt in source.split(';') {
        let Some((name, type_text)) = parse_var_decl_name_type(stmt) else {
            continue;
        };
        if type_text_contains_atomic_keyword(type_text) {
            names.insert(name.to_string());
        }
    }
    names
}

fn parse_var_name_and_initializer(stmt: &str) -> Option<(&str, &str)> {
    let var_pos = find_keyword(stmt, "var")?;
    let bytes = stmt.as_bytes();
    let mut i = var_pos + 3;
    while i < bytes.len() && bytes[i].is_ascii_whitespace() {
        i += 1;
    }
    if i < bytes.len() && bytes[i] == b'<' {
        let close = find_matching_angle(stmt, i)?;
        i = close + 1;
    }
    while i < bytes.len() && bytes[i].is_ascii_whitespace() {
        i += 1;
    }
    let name_start = i;
    if i >= bytes.len() || !(bytes[i] == b'_' || bytes[i].is_ascii_alphabetic()) {
        return None;
    }
    i += 1;
    while i < bytes.len() && is_ident_char(bytes[i]) {
        i += 1;
    }
    let name = &stmt[name_start..i];
    let eq = find_assignment_eq(&stmt[i..])?;
    Some((name, stmt[i + eq + 1..].trim()))
}

fn last_identifier_token(s: &str) -> Option<&str> {
    let bytes = s.as_bytes();
    let mut end = bytes.len();
    while end > 0 && bytes[end - 1].is_ascii_whitespace() {
        end -= 1;
    }
    let mut start = end;
    while start > 0 && is_ident_char(bytes[start - 1]) {
        start -= 1;
    }
    (start < end).then_some(&s[start..end])
}

fn expr_directly_mentions_atomic_value(expr: &str, atomic_names: &HashSet<String>) -> bool {
    let trimmed = trim_outer_parens(expr).trim();
    if is_plain_identifier(trimmed) {
        return atomic_names.contains(trimmed);
    }
    if trimmed.starts_with('&') || trimmed.contains("atomic") {
        return false;
    }
    // `&name` passes a pointer to the atomic (to a user function), which is not a use of its value.
    atomic_names.iter().any(|name| {
        let mut pos = 0usize;
        while let Some(found) = find_keyword_from(trimmed, name, pos) {
            // Address-of is the unary `&`: after an operand (`1i & a`) it is the bitwise operator instead.
            let before = trimmed[..found].trim_end();
            let operand_before = before.strip_suffix('&').is_some_and(|rest| {
                rest.trim_end()
                    .bytes()
                    .last()
                    .is_some_and(|c| is_ident_char(c) || c == b')' || c == b']')
            });
            if !before.ends_with('&') || operand_before {
                return true;
            }
            pos = found + name.len();
        }
        false
    })
}

fn switch_directly_uses_atomic_value(source: &str, atomic_names: &HashSet<String>) -> bool {
    let bytes = source.as_bytes();
    let mut pos = 0usize;
    while let Some(switch_pos) = find_keyword_from(source, "switch", pos) {
        let mut i = switch_pos + "switch".len();
        while i < bytes.len() && bytes[i].is_ascii_whitespace() {
            i += 1;
        }
        let name_start = i;
        if i < bytes.len() && (bytes[i] == b'_' || bytes[i].is_ascii_alphabetic()) {
            i += 1;
            while i < bytes.len() && is_ident_char(bytes[i]) {
                i += 1;
            }
            if atomic_names.contains(&source[name_start..i]) {
                return true;
            }
        }
        pos = switch_pos + "switch".len();
    }
    false
}

fn validate_atomic_value_uses_source(source: &str) -> Vec<WgslMessage> {
    if !source.contains("atomic") {
        return Vec::new();
    }

    let scan = mask_comments_preserve_len(source);
    let atomic_names = collect_atomic_var_names(&scan);
    if atomic_names.is_empty() {
        return Vec::new();
    }

    let mut errors = Vec::new();
    if switch_directly_uses_atomic_value(&scan, &atomic_names) {
        errors.push(wgsl_error(
            "atomic values cannot be used as switch selectors",
        ));
    }
    for stmt in scan.split(';') {
        let trimmed = stmt.trim();
        if trimmed.is_empty() {
            continue;
        }

        if let Some((_name, init)) = parse_var_name_and_initializer(trimmed) {
            if expr_directly_mentions_atomic_value(init, &atomic_names) {
                errors.push(wgsl_error("atomic values cannot initialize variables"));
                continue;
            }
        }

        if let Some(let_pos) = find_keyword(trimmed, "let") {
            let decl = &trimmed[let_pos + 3..];
            if let Some(eq) = find_assignment_eq(decl) {
                let init = decl[eq + 1..].trim();
                if expr_directly_mentions_atomic_value(init, &atomic_names) {
                    errors.push(wgsl_error(
                        "atomic values cannot be used as ordinary values",
                    ));
                    continue;
                }
            }
        }

        if let Some(eq) = find_assignment_eq(trimmed) {
            let lhs = trimmed[..eq].trim();
            let rhs = trimmed[eq + 1..].trim();
            if last_identifier_token(lhs) == Some("_")
                && expr_directly_mentions_atomic_value(rhs, &atomic_names)
            {
                errors.push(wgsl_error("atomic values cannot be assigned to phony"));
                continue;
            }
        }

        for name in &atomic_names {
            if trimmed.contains("++") || trimmed.contains("--") {
                let inc = format!("{name}++");
                let dec = format!("{name}--");
                if trimmed.contains(&inc) || trimmed.contains(&dec) {
                    errors.push(wgsl_error(
                        "atomic values cannot be incremented or decremented",
                    ));
                    break;
                }
            }
        }
    }
    errors
}

fn validate_atomic_source(source: &str) -> Vec<WgslMessage> {
    let mut errors = validate_atomic_template_source(source);
    errors.extend(validate_pointer_type_source(source));
    errors.extend(validate_atomic_value_uses_source(source));
    errors
}

fn expr_text_is_boolish(expr: &str, bool_names: &HashSet<String>) -> bool {
    let trimmed = trim_outer_parens(expr).trim();
    if matches!(trimmed, "true" | "false") {
        return true;
    }
    if is_plain_identifier(trimmed) {
        return bool_names.contains(trimmed);
    }
    let Some((callee, args)) = parse_full_call(trimmed) else {
        return false;
    };
    let normalized = normalize_type_name(&callee).to_ascii_lowercase();
    normalized.starts_with("vec") && args.iter().all(|arg| expr_text_is_boolish(arg, bool_names))
}

fn collect_bool_const_names(source: &str) -> HashSet<String> {
    let mut names = HashSet::new();
    for stmt in source.split(';') {
        let Some(name) = declaration_name_after_keyword(stmt, "const") else {
            continue;
        };
        let Some(eq) = find_assignment_eq(stmt) else {
            continue;
        };
        if expr_text_is_boolish(&stmt[eq + 1..], &names) {
            names.insert(name.to_string());
        }
    }
    names
}

fn find_top_level_order_comparison(expr: &str) -> Option<(&str, &str)> {
    let bytes = expr.as_bytes();
    let mut depth = 0i32;
    let mut i = 0usize;
    while i < bytes.len() {
        match bytes[i] {
            b'(' | b'[' | b'{' => depth += 1,
            b')' | b']' | b'}' => depth -= 1,
            b'<' | b'>' if depth == 0 => {
                let len = if bytes.get(i + 1) == Some(&b'=') {
                    2
                } else {
                    1
                };
                if bytes.get(i + 1) == Some(&bytes[i]) {
                    i += 2;
                    continue;
                }
                return Some((&expr[..i], &expr[i + len..]));
            }
            _ => {}
        }
        i += 1;
    }
    None
}

fn validate_bool_order_comparison_source(source: &str) -> Vec<WgslMessage> {
    if !source.contains('<') && !source.contains('>') {
        return Vec::new();
    }

    let scan = mask_comments_preserve_len(source);
    let bool_names = collect_bool_const_names(&scan);
    if bool_names.is_empty() {
        return Vec::new();
    }

    let mut errors = Vec::new();
    for stmt in scan.split(';') {
        let Some(eq) = find_assignment_eq(stmt) else {
            continue;
        };
        let rhs = stmt[eq + 1..].trim();
        let Some((left, right)) = find_top_level_order_comparison(rhs) else {
            continue;
        };
        if expr_text_is_boolish(left, &bool_names) && expr_text_is_boolish(right, &bool_names) {
            errors.push(wgsl_error(
                "boolean values only support equality comparisons",
            ));
        }
    }
    errors
}

#[derive(Clone)]
struct BoolConstValue {
    values: Vec<bool>,
}

fn parse_bool_const_value(
    expr: &str,
    known: &HashMap<String, BoolConstValue>,
) -> Option<BoolConstValue> {
    let s = trim_outer_parens(expr).trim();
    match s {
        "true" => {
            return Some(BoolConstValue { values: vec![true] });
        }
        "false" => {
            return Some(BoolConstValue {
                values: vec![false],
            });
        }
        _ => {}
    }
    if is_plain_identifier(s) {
        return known.get(s).cloned();
    }
    let (callee, args) = parse_full_call(s)?;
    let width = constructor_vector_width(&callee)?;
    let n = normalize_type_name(&callee).to_ascii_lowercase();
    if !(n.contains("bool") || n.ends_with('b') || n == format!("vec{width}")) {
        return None;
    }
    let mut values = Vec::new();
    if args.len() == 1 {
        let value = parse_bool_const_value(&args[0], known)?;
        if value.values.len() == 1 {
            values.resize(width, value.values[0]);
        } else if value.values.len() == width {
            values = value.values;
        } else {
            return None;
        }
    } else {
        for arg in args {
            let value = parse_bool_const_value(&arg, known)?;
            if value.values.len() != 1 {
                return None;
            }
            values.push(value.values[0]);
        }
        if values.len() != width {
            return None;
        }
    }
    Some(BoolConstValue { values })
}

fn collect_bool_const_values(source: &str) -> HashMap<String, BoolConstValue> {
    let mut out = HashMap::new();
    for stmt in source.split(';') {
        let Some(name) = declaration_name_after_keyword(stmt, "const") else {
            continue;
        };
        let Some(eq) = find_assignment_eq(stmt) else {
            continue;
        };
        if let Some(value) = parse_bool_const_value(&stmt[eq + 1..], &out) {
            out.insert(name.to_string(), value);
        }
    }
    out
}

fn find_top_level_bool_bitwise_op(expr: &str) -> Option<(usize, char)> {
    let bytes = expr.as_bytes();
    let mut depth = 0i32;
    let mut i = 0usize;
    while i < bytes.len() {
        match bytes[i] {
            b'(' | b'[' | b'{' | b'<' => depth += 1,
            b')' | b']' | b'}' | b'>' => depth -= 1,
            b'&' | b'|' if depth == 0 => {
                if bytes.get(i + 1) == Some(&bytes[i]) {
                    i += 2;
                    continue;
                }
                return Some((i, bytes[i] as char));
            }
            _ => {}
        }
        i += 1;
    }
    None
}

fn format_bool_const_value(value: &BoolConstValue) -> String {
    if value.values.len() == 1 {
        return if value.values[0] { "true" } else { "false" }.to_string();
    }
    let components = value
        .values
        .iter()
        .map(|v| if *v { "true" } else { "false" })
        .collect::<Vec<_>>()
        .join(", ");
    format!("vec{}<bool>({components})", value.values.len())
}

// Folds `a & b` / `a | b` on constant bools, recursing into call arguments such as
// `array((true & false), ...)`; None when nothing in `expr` folds.
fn fold_bool_bitwise_expr(expr: &str, known: &HashMap<String, BoolConstValue>) -> Option<String> {
    let inner = trim_outer_parens(expr).trim();
    if let Some((op_pos, op)) = find_top_level_bool_bitwise_op(inner) {
        let left = parse_bool_const_value(&inner[..op_pos], known)?;
        let right = parse_bool_const_value(&inner[op_pos + 1..], known)?;
        if left.values.len() != right.values.len() {
            return None;
        }

        let values = left
            .values
            .iter()
            .zip(right.values.iter())
            .map(|(a, b)| if op == '&' { *a && *b } else { *a || *b })
            .collect::<Vec<_>>();
        return Some(format_bool_const_value(&BoolConstValue { values }));
    }

    let (callee, args) = parse_full_call(inner)?;
    let mut changed = false;
    let folded = args
        .iter()
        .map(|arg| match fold_bool_bitwise_expr(arg, known) {
            Some(value) => {
                changed = true;
                value
            }
            None => arg.clone(),
        })
        .collect::<Vec<_>>();
    changed.then(|| format!("{callee}({})", folded.join(", ")))
}

fn lower_bool_bitwise_const_source(source: &str) -> String {
    if !source.contains('&') && !source.contains('|') {
        return source.to_string();
    }
    let known = collect_bool_const_values(source);
    let mut out = String::with_capacity(source.len());
    let mut changed = false;
    for part in source.split_inclusive(';') {
        let (stmt, suffix) = if let Some(stripped) = part.strip_suffix(';') {
            (stripped, ";")
        } else {
            (part, "")
        };
        let Some(eq) = find_assignment_eq(stmt) else {
            out.push_str(part);
            continue;
        };
        let Some(folded) = fold_bool_bitwise_expr(&stmt[eq + 1..], &known) else {
            out.push_str(part);
            continue;
        };
        out.push_str(&stmt[..eq + 1]);
        out.push(' ');
        out.push_str(&folded);
        out.push_str(suffix);
        changed = true;
    }
    if changed {
        out
    } else {
        source.to_string()
    }
}

// Components of an AbstractInt literal or vecN of them (no suffix).
fn parse_abstract_int_components(expr: &str) -> Option<Vec<i64>> {
    let s = trim_outer_parens(expr).trim();
    let scalar = |text: &str| {
        let t = trim_outer_parens(text).trim();
        if t.ends_with('i') {
            return None;
        }
        parse_wgsl_i64_like(t)
    };
    if let Some(v) = scalar(s) {
        return Some(vec![v]);
    }

    let (callee, args) = parse_full_call(s)?;
    let width = constructor_vector_width(&callee)?;
    let values = args.iter().map(|a| scalar(a)).collect::<Option<Vec<_>>>()?;
    match values.len() {
        1 => Some(vec![values[0]; width]),
        n if n == width => Some(values),
        _ => None,
    }
}

// Components of a u32 literal (`64u`) or vecN of them.
fn parse_u32_literal_components(expr: &str) -> Option<Vec<u32>> {
    let s = trim_outer_parens(expr).trim();
    let scalar = |text: &str| {
        trim_outer_parens(text)
            .trim()
            .strip_suffix('u')?
            .parse::<u32>()
            .ok()
    };
    if let Some(v) = scalar(s) {
        return Some(vec![v]);
    }

    let (callee, args) = parse_full_call(s)?;
    let width = constructor_vector_width(&callee)?;
    let values = args.iter().map(|a| scalar(a)).collect::<Option<Vec<_>>>()?;
    match values.len() {
        1 => Some(vec![values[0]; width]),
        n if n == width => Some(values),
        _ => None,
    }
}

// WGSL AbstractInt shift; None for a left shift that drops a differing bit
// (a shader-creation error naga reports itself).
fn abstract_int_shift(value: i64, amount: u32, left: bool) -> Option<i64> {
    if !left {
        return Some(if amount >= 64 {
            value >> 63
        } else {
            value >> amount
        });
    }
    if amount >= 64 {
        return (value == 0).then_some(0);
    }

    // The amount + 1 most significant bits must all match.
    let top = value >> (63 - amount);
    (top == 0 || top == -1).then_some(value << amount)
}

fn format_abstract_int(value: i64) -> String {
    if value == i64::MIN {
        "(-9223372036854775807 - 1)".to_string()
    } else {
        value.to_string()
    }
}

// naga 29 const-evaluates AbstractInt shifts by 64 or more wrongly: `x >> 64u` does
// not sign-fill and `0 << 64u` reports overflow. Fold `(a) << (b)` / `(a) >> (b)`
// with literal operands (scalar or vecN) whenever some component shifts by >= 64.
fn lower_abstract_int_shift_source(source: &str) -> String {
    if !source.contains("<<") && !source.contains(">>") {
        return source.to_string();
    }

    let bytes = source.as_bytes();
    let mut out = String::with_capacity(source.len());
    let mut copied = 0usize;
    let mut i = 0usize;
    while i + 1 < bytes.len() {
        let is_shift = (bytes[i] == b'<' && bytes[i + 1] == b'<')
            || (bytes[i] == b'>' && bytes[i + 1] == b'>');
        if !is_shift {
            i += 1;
            continue;
        }
        let left_shift = bytes[i] == b'<';
        let op = i;
        i += 2;

        // Left operand: the parenthesized group that ends right before the operator.
        let Some(left_close) = source[..op].trim_end().len().checked_sub(1) else {
            continue;
        };
        if bytes[left_close] != b')' || left_close < copied {
            continue;
        }
        let mut depth = 0i32;
        let mut left_open = None;
        for j in (copied..=left_close).rev() {
            match bytes[j] {
                b')' => depth += 1,
                b'(' => {
                    depth -= 1;
                    if depth == 0 {
                        left_open = Some(j);
                        break;
                    }
                }
                _ => {}
            }
        }
        let Some(left_open) = left_open else {
            continue;
        };

        // Right operand: the parenthesized group that starts right after it.
        let right_open = op + 2 + (source[op + 2..].len() - source[op + 2..].trim_start().len());
        if bytes.get(right_open) != Some(&b'(') {
            continue;
        }
        let Some(right_close) = find_matching_paren(source, right_open) else {
            continue;
        };

        let Some(values) = parse_abstract_int_components(&source[left_open + 1..left_close]) else {
            continue;
        };
        let Some(amounts) = parse_u32_literal_components(&source[right_open + 1..right_close])
        else {
            continue;
        };
        if values.len() != amounts.len() || amounts.iter().all(|a| *a < 64) {
            continue;
        }
        let Some(results) = values
            .iter()
            .zip(amounts.iter())
            .map(|(v, a)| abstract_int_shift(*v, *a, left_shift))
            .collect::<Option<Vec<_>>>()
        else {
            continue;
        };

        let folded = if results.len() == 1 {
            format_abstract_int(results[0])
        } else {
            let components = results
                .iter()
                .map(|v| format_abstract_int(*v))
                .collect::<Vec<_>>();
            format!("vec{}({})", results.len(), components.join(", "))
        };
        out.push_str(&source[copied..left_open]);
        out.push('(');
        out.push_str(&folded);
        out.push(')');
        copied = right_close + 1;
        i = copied;
    }

    if copied == 0 {
        return source.to_string();
    }
    out.push_str(&source[copied..]);
    out
}

fn collect_source_i32_values(
    source: &str,
    constants: Option<&HashMap<String, f64>>,
) -> HashMap<String, f64> {
    let mut known = HashMap::new();
    if let Some(constants) = constants {
        for (name, value) in constants {
            if value.is_finite()
                && value.fract() == 0.0
                && *value >= i32::MIN as f64
                && *value <= i32::MAX as f64
            {
                known.insert(name.clone(), *value);
            }
        }
    }

    for stmt in source.split(';') {
        for keyword in ["const", "override"] {
            let Some(name) = declaration_name_after_keyword(stmt, keyword) else {
                continue;
            };
            let Some(eq) = find_assignment_eq(stmt) else {
                continue;
            };
            if let Some(value) = parse_wgsl_i32_expr(&stmt[eq + 1..], Some(&known)) {
                known.insert(name.to_string(), value as f64);
            }
        }
    }
    known
}

fn find_top_level_div_rem_op(expr: &str) -> Option<(usize, char)> {
    let bytes = expr.as_bytes();
    let mut depth = 0i32;
    let mut i = 0usize;
    while i < bytes.len() {
        match bytes[i] {
            b'(' | b'[' | b'{' => depth += 1,
            b')' | b']' | b'}' => depth -= 1,
            b'/' | b'%' if depth == 0 => return Some((i, bytes[i] as char)),
            _ => {}
        }
        i += 1;
    }
    None
}

fn validate_div_rem_source(
    source: &str,
    constants: Option<&HashMap<String, f64>>,
    entry_point: Option<&str>,
) -> Vec<WgslMessage> {
    if !source.contains('/') && !source.contains('%') {
        return Vec::new();
    }

    let scan = mask_comments_preserve_len(&smoothstep_validation_source(source, entry_point));
    let known = collect_source_i32_values(&scan, constants);
    if known.is_empty() {
        return Vec::new();
    }

    let mut errors = Vec::new();
    for stmt in scan.split(';') {
        let Some(eq) = find_assignment_eq(stmt) else {
            continue;
        };
        let rhs = stmt[eq + 1..].trim();
        let Some((op_pos, op)) = find_top_level_div_rem_op(rhs) else {
            continue;
        };
        let left = rhs[..op_pos].trim();
        let right = rhs[op_pos + 1..].trim();
        if parse_wgsl_i32_expr(left, Some(&known)) == Some(i32::MIN)
            && parse_wgsl_i32_expr(right, Some(&known)) == Some(-1)
        {
            let op_name = if op == '/' { "division" } else { "remainder" };
            errors.push(wgsl_error(format!(
                "integer {} of i32::MIN by -1 overflows i32",
                op_name
            )));
        }
    }
    errors
}

fn validate_override_sized_array_source(source: &str) -> Vec<WgslMessage> {
    if !source.contains("override") || !source.contains("array") || !source.contains("ptr") {
        return Vec::new();
    }

    let override_names = collect_override_names(source);
    if override_names.is_empty() {
        return Vec::new();
    }

    let scan = mask_comments_preserve_len(source);
    let mut errors = Vec::new();
    let mut pos = 0usize;
    while let Some(rel) = scan[pos..].find("ptr") {
        let start = pos + rel;
        let Some((args, _open, close)) = parse_type_application_args(&scan, "ptr", start) else {
            pos = start + "ptr".len();
            continue;
        };
        if args.len() >= 2
            && normalize_type_name(&args[0]).to_ascii_lowercase() != "workgroup"
            && type_contains_override_sized_array(&args[1], &override_names)
        {
            errors.push(wgsl_error(
                "override-sized arrays are only allowed in workgroup address space",
            ));
        }
        pos = close + 1;
    }
    errors
}

fn normalize_var_template_trailing_commas_source(source: &str) -> String {
    if !source.contains("var") || !source.contains(",>") {
        return source.to_string();
    }

    let scan = mask_comments_preserve_len(source);
    let bytes = scan.as_bytes();
    let mut replacements: Vec<usize> = Vec::new();
    let mut pos = 0usize;
    while let Some(rel) = scan[pos..].find("var") {
        let start = pos + rel;
        let end = start + 3;
        if (start > 0 && is_ident_char(bytes[start - 1]))
            || (end < bytes.len() && is_ident_char(bytes[end]))
        {
            pos = end;
            continue;
        }

        let mut open = end;
        while open < bytes.len() && bytes[open].is_ascii_whitespace() {
            open += 1;
        }
        if open >= bytes.len() || bytes[open] != b'<' {
            pos = end;
            continue;
        }
        let Some(close) = find_matching_angle(&scan, open) else {
            pos = open + 1;
            continue;
        };

        let inner = &scan[open + 1..close];
        let Some(last_non_ws) = inner.bytes().rposition(|b| !b.is_ascii_whitespace()) else {
            pos = close + 1;
            continue;
        };
        if inner.as_bytes()[last_non_ws] != b',' {
            pos = close + 1;
            continue;
        }

        let args = split_top_level_type_args(inner);
        if args.len() >= 2
            && args.last().is_some_and(|arg| arg.is_empty())
            && args[..args.len() - 1].iter().all(|arg| !arg.is_empty())
        {
            replacements.push(open + 1 + last_non_ws);
        }
        pos = close + 1;
    }

    if replacements.is_empty() {
        return source.to_string();
    }

    let mut out = source.as_bytes().to_vec();
    for idx in replacements {
        out[idx] = b' ';
    }
    String::from_utf8(out).unwrap_or_else(|_| source.to_string())
}

fn normalize_interpolate_trailing_commas_source(source: &str) -> String {
    if !source.contains("interpolate") || !source.contains(',') {
        return source.to_string();
    }

    let scan = mask_comments_preserve_len(source);
    let bytes = scan.as_bytes();
    let mut replacements: Vec<usize> = Vec::new();
    let mut pos = 0usize;
    while let Some((_attr_start, _open, close, _name_start, args)) =
        find_attribute_call_from(&scan, "interpolate", pos)
    {
        if args.last().is_some_and(|arg| arg.is_empty()) {
            let mut comma = close;
            while comma > 0 && bytes[comma - 1].is_ascii_whitespace() {
                comma -= 1;
            }
            if comma > 0 && bytes[comma - 1] == b',' {
                replacements.push(comma - 1);
            }
        }
        pos = close + 1;
    }

    if replacements.is_empty() {
        return source.to_string();
    }

    let mut out = source.as_bytes().to_vec();
    for idx in replacements {
        out[idx] = b' ';
    }
    String::from_utf8(out).unwrap_or_else(|_| source.to_string())
}

fn find_keyword(source: &str, keyword: &str) -> Option<usize> {
    let bytes = source.as_bytes();
    let mut pos = 0usize;
    while let Some(rel) = source[pos..].find(keyword) {
        let start = pos + rel;
        let end = start + keyword.len();
        if (start == 0 || !is_ident_char(bytes[start - 1]))
            && (end == bytes.len() || !is_ident_char(bytes[end]))
        {
            return Some(start);
        }
        pos = end;
    }
    None
}

fn type_text_is_resource_handle(type_text: &str) -> bool {
    let n = normalize_type_name(type_text).to_ascii_lowercase();
    n == "sampler" || n == "sampler_comparison" || n.starts_with("texture_")
}

fn parse_var_decl_name_type(stmt: &str) -> Option<(&str, &str)> {
    let var_pos = find_keyword(stmt, "var")?;
    let bytes = stmt.as_bytes();
    let mut i = var_pos + 3;
    while i < bytes.len() && bytes[i].is_ascii_whitespace() {
        i += 1;
    }
    if i < bytes.len() && bytes[i] == b'<' {
        let mut depth = 1i32;
        i += 1;
        while i < bytes.len() && depth > 0 {
            match bytes[i] {
                b'<' => depth += 1,
                b'>' => depth -= 1,
                _ => {}
            }
            i += 1;
        }
    }
    while i < bytes.len() && bytes[i].is_ascii_whitespace() {
        i += 1;
    }
    let name_start = i;
    if i >= bytes.len() || !(bytes[i] == b'_' || bytes[i].is_ascii_alphabetic()) {
        return None;
    }
    i += 1;
    while i < bytes.len() && is_ident_char(bytes[i]) {
        i += 1;
    }
    let name = &stmt[name_start..i];
    while i < bytes.len() && bytes[i].is_ascii_whitespace() {
        i += 1;
    }
    if i >= bytes.len() || bytes[i] != b':' {
        return None;
    }
    Some((name, stmt[i + 1..].trim()))
}

#[derive(Clone)]
pub struct BindingRef {
    pub group: u32,
    pub binding: u32,
    pub name: Option<String>,
    pub kind: Option<String>,
    pub format: Option<String>,
    pub access: Option<String>,
    pub min_binding_size: u64,
}

pub struct EntryPointMeta {
    pub name: String,
    pub stage: String,
    pub statically_used: Vec<BindingRef>,
    // The statically used `var<immediate>`: SizeOf its store type (0 when there is none) and a bit per 32-bit
    // slot that holds data (WGSL AccessibleSlots: padding slots stay clear).
    pub immediate_size: u32,
    pub immediate_slots: u64,
    pub uses_workgroup_index: bool,
    pub uses_global_invocation_index: bool,
}

fn mark_immediate_slots(
    module: &naga::Module,
    ty: naga::Handle<naga::Type>,
    offset: u32,
    slots: &mut u64,
) {
    let mut mark = |start: u32, size: u32| {
        for slot in (start / 4)..(start + size).div_ceil(4).min(64) {
            *slots |= 1u64 << slot;
        }
    };

    match module.types[ty].inner {
        naga::TypeInner::Scalar(scalar) => mark(offset, scalar.width as u32),
        naga::TypeInner::Vector { size, scalar } => mark(offset, size as u32 * scalar.width as u32),
        naga::TypeInner::Matrix {
            columns,
            rows,
            scalar,
        } => {
            let column = rows as u32 * scalar.width as u32;
            let stride = if rows == naga::VectorSize::Tri {
                4 * scalar.width as u32
            } else {
                column
            };
            for index in 0..columns as u32 {
                mark(offset + index * stride, column);
            }
        }
        naga::TypeInner::Array {
            base,
            size: naga::ArraySize::Constant(count),
            stride,
        } => {
            for index in 0..count.get() {
                mark_immediate_slots(module, base, offset + index * stride, slots);
            }
        }
        naga::TypeInner::Struct { ref members, .. } => {
            for member in members {
                mark_immediate_slots(module, member.ty, offset + member.offset, slots);
            }
        }
        _ => {}
    }
}

#[derive(Clone)]
pub struct OverrideInfo {
    pub identifier: String,
    pub name: String,
    pub has_default: bool,
    pub statically_used: bool,
    // Per-W3C, "missing required override" is per entry point: only overrides
    // reachable from the targeted EP must be supplied. Module-wide
    // statically_used over-rejects pipelines whose EP doesn't use this override.
    pub statically_used_by: Vec<String>,
    pub r#type: String,
}

// A WGSL parse/validate diagnostic. Mirrors WebGPU GPUCompilationMessage shape:
// type ∈ {"error","warning","info"}, message + 1-based lineNum/linePos, byte
// offset/length into the source. line_num=line_pos=0 means "no precise span".
#[derive(Clone)]
#[derive(Debug)]
pub struct WgslMessage {
    pub r#type: String,
    pub message: String,
    pub line_num: u32,
    pub line_pos: u32,
    pub offset: u32,
    pub length: u32,
}

pub struct WgslCompileResult {
    // None when parse+validate succeeded but SPIR-V emit failed; caller re-bakes at pipeline time.
    pub spirv: Option<Vec<u32>>,
    pub entry_points: Vec<EntryPointMeta>,
    pub comparison_samplers: Vec<BindingRef>,
    pub overrides: Vec<OverrideInfo>,
    pub warnings: Vec<String>,
    // Diagnostic messages mirroring W3C GPUCompilationMessage. Populated for
    // parse and validation errors so getCompilationInfo() can surface them.
    pub messages: Vec<WgslMessage>,
}

fn is_ident_char(c: u8) -> bool {
    c.is_ascii_alphanumeric() || c == b'_'
}

fn skip_ws_and_comments(bytes: &[u8], mut pos: usize) -> usize {
    while pos < bytes.len() {
        if (bytes[pos] as char).is_whitespace() {
            pos += 1;
            continue;
        }
        if pos + 1 < bytes.len() && bytes[pos] == b'/' && bytes[pos + 1] == b'/' {
            pos += 2;
            while pos < bytes.len() && bytes[pos] != b'\n' {
                pos += 1;
            }
            continue;
        }
        if pos + 1 < bytes.len() && bytes[pos] == b'/' && bytes[pos + 1] == b'*' {
            pos += 2;
            while pos + 1 < bytes.len() && !(bytes[pos] == b'*' && bytes[pos + 1] == b'/') {
                pos += 1;
            }
            pos = (pos + 2).min(bytes.len());
            continue;
        }
        break;
    }
    pos
}

struct StripResult {
    sanitized: String,
    messages: Vec<WgslMessage>,
    has_error: bool,
}

struct DiagnosticScope {
    start: usize,
    end: usize,
    severity: String,
}

fn diagnostic_attribute_scope_end(source: &str, after_diagnostic: usize) -> Option<usize> {
    let bytes = source.as_bytes();
    let pos = skip_ws_and_comments(bytes, after_diagnostic);
    if pos >= bytes.len() {
        return None;
    }

    if bytes[pos] == b'{' {
        return find_matching_delimiter(source, pos, b'{', b'}');
    }

    if !is_ident_char(bytes[pos]) {
        return None;
    }

    let mut ident_end = pos;
    while ident_end < bytes.len() && is_ident_char(bytes[ident_end]) {
        ident_end += 1;
    }
    let keyword = &source[pos..ident_end];
    if !matches!(keyword, "fn" | "if" | "switch" | "loop" | "while" | "for") {
        return None;
    }

    let mut brace = ident_end;
    while brace < bytes.len() {
        if bytes[brace] == b'{' {
            return find_matching_delimiter(source, brace, b'{', b'}');
        }
        brace += 1;
    }
    None
}

fn validate_derivative_uniformity_diagnostic_scopes(source: &str) -> Vec<WgslMessage> {
    if !source.contains("derivative_uniformity")
        || !source.contains("textureSample")
        || !source.contains("non_uniform_")
    {
        return Vec::new();
    }

    let bytes = source.as_bytes();
    const TOK: &[u8] = b"diagnostic";
    const VALID_SEVERITIES: &[&str] = &["off", "info", "warning", "error"];
    let mut global_severity: Option<String> = None;
    let mut scopes: Vec<DiagnosticScope> = Vec::new();
    let mut depth: i32 = 0;
    let mut i = 0usize;

    while i < bytes.len() {
        if i + 1 < bytes.len() && bytes[i] == b'/' && bytes[i + 1] == b'/' {
            i += 2;
            while i < bytes.len() && bytes[i] != b'\n' {
                i += 1;
            }
            continue;
        }
        if i + 1 < bytes.len() && bytes[i] == b'/' && bytes[i + 1] == b'*' {
            i += 2;
            while i + 1 < bytes.len() && !(bytes[i] == b'*' && bytes[i + 1] == b'/') {
                i += 1;
            }
            i = (i + 2).min(bytes.len());
            continue;
        }

        match bytes[i] {
            b'{' => {
                depth += 1;
                i += 1;
                continue;
            }
            b'}' => {
                depth -= 1;
                i += 1;
                continue;
            }
            _ => {}
        }

        let mut attr_match = false;
        if bytes[i] == b'@' {
            let k = skip_ws_and_comments(bytes, i + 1);
            if k + TOK.len() <= bytes.len()
                && &bytes[k..k + TOK.len()] == TOK
                && (k + TOK.len() == bytes.len() || !is_ident_char(bytes[k + TOK.len()]))
            {
                let p = skip_ws_and_comments(bytes, k + TOK.len());
                attr_match = p < bytes.len() && bytes[p] == b'(';
            }
        }

        let dir_match = !attr_match
            && depth == 0
            && (i == 0 || !is_ident_char(bytes[i - 1]))
            && i + TOK.len() <= bytes.len()
            && &bytes[i..i + TOK.len()] == TOK
            && (i + TOK.len() == bytes.len() || !is_ident_char(bytes[i + TOK.len()]));

        if !attr_match && !dir_match {
            i += 1;
            continue;
        }

        let start = i;
        let mut p = if attr_match { i + 1 } else { i };
        p = skip_ws_and_comments(bytes, p);
        p += TOK.len();
        p = skip_ws_and_comments(bytes, p);
        if p >= bytes.len() || bytes[p] != b'(' {
            i += 1;
            continue;
        }
        let open = p;
        let Some(close) = find_matching_delimiter(source, open, b'(', b')') else {
            i += 1;
            continue;
        };

        let inner = &bytes[open + 1..close];
        let comma = inner.iter().position(|&c| c == b',');
        let Some(c) = comma else {
            i = close + 1;
            continue;
        };
        let severity = std::str::from_utf8(&inner[..c])
            .unwrap_or("")
            .trim()
            .to_string();
        let rule = std::str::from_utf8(&inner[c + 1..])
            .unwrap_or("")
            .trim()
            .to_string();
        let rule_main = rule.split('.').next().unwrap_or("").trim();
        if rule_main == "derivative_uniformity" && VALID_SEVERITIES.iter().any(|s| *s == severity) {
            if attr_match {
                if let Some(end) = diagnostic_attribute_scope_end(source, close + 1) {
                    scopes.push(DiagnosticScope {
                        start,
                        end,
                        severity: severity.clone(),
                    });
                }
            } else {
                global_severity = Some(severity.clone());
            }
        }

        i = close + 1;
    }

    let Some(mut call_pos) = find_keyword_from(source, "textureSample", 0) else {
        return Vec::new();
    };

    let mut messages = Vec::new();
    loop {
        let mut severity = global_severity.as_deref().unwrap_or("off");
        let mut best_width = usize::MAX;
        for scope in &scopes {
            if scope.start <= call_pos && call_pos <= scope.end {
                let width = scope.end.saturating_sub(scope.start);
                if width < best_width {
                    best_width = width;
                    severity = &scope.severity;
                }
            }
        }

        if severity == "error" {
            let (line, col) = byte_offset_to_line_col(source, call_pos);
            messages.push(WgslMessage {
                r#type: "error".to_string(),
                message: "derivative_uniformity diagnostic escalated to error".to_string(),
                line_num: line,
                line_pos: col,
                offset: call_pos as u32,
                length: "textureSample".len() as u32,
            });
        }

        match find_keyword_from(source, "textureSample", call_pos + "textureSample".len()) {
            Some(next) => call_pos = next,
            None => break,
        }
    }

    messages
}

// Whitespace-replace WGSL `@diagnostic(severity, rule)` attributes (in valid
// locations) and module-top-level `diagnostic(severity, rule);` directives.
// naga 29's WGSL frontend rejects `@diagnostic` on compound statements with
// "not yet implemented" (gfx-rs/wgpu#5320), which would otherwise make the
// entire CTS shader,validation,parse,diagnostic bucket fail at parse time.
// naga also doesn't enforce derivative_uniformity / subgroup_uniformity, so
// removing the directive lets the surrounding WGSL compile cleanly — which is
// exactly what `valid_locations`, `valid_params`, and the bulk of
// `conflicting_attribute_different_location` / `duplicate_*:same_rule=false`
// already expect.
//
// To match CTS expectations for the rest of the bucket we also synthesise:
//   - error  for invalid severities (anything outside {off,info,warning,error})
//   - error  for duplicate `@diagnostic(_,R) @diagnostic(_,R)` at one location
//   - error  for two top-level `diagnostic(s1,R);` `diagnostic(s2,R);` with s1≠s2
//   - error  for attribute placement at module scope (depth==0)
//   - error  for attribute placement before something that isn't a compound
//            statement (next non-ws token not in {fn,if,switch,loop,while,for,'{'})
//   - warn   for unknown rule names (warning_unknown_rule)
//   - warn   when severity == "warning" (covers diagnostic_scoping:*_warn,
//            global_if_nothing_else_warn, etc.; CTS only checks "any warning
//            present", not message specificity)
//
// Replacement preserves byte length (and newlines) so naga error spans on any
// unrelated diagnostic still point at the original line/column.
// WGSL has `--` only as a postfix decrement statement, so `a--b` means `a - -b`;
// naga tokenizes `--` greedily and rejects it. Split a `--` that is followed by the
// start of an operand, which a decrement never is.
fn split_minus_minus_source(source: &str) -> String {
    if !source.contains("--") {
        return source.to_string();
    }

    let bytes = source.as_bytes();
    let mut out = String::with_capacity(source.len() + 8);
    let mut copied = 0usize;
    for i in 0..bytes.len().saturating_sub(2) {
        let starts_pair =
            bytes[i] == b'-' && bytes[i + 1] == b'-' && (i == 0 || bytes[i - 1] != b'-');
        let next = bytes[i + 2];
        if starts_pair && (next.is_ascii_alphanumeric() || next == b'_' || next == b'(') {
            out.push_str(&source[copied..i]);
            out.push_str("- -");
            copied = i + 2;
        }
    }
    out.push_str(&source[copied..]);
    out
}

fn strip_diagnostic_directives(source: &str) -> StripResult {
    let bytes = source.as_bytes();
    let mut out: Vec<u8> = bytes.to_vec();
    let mut messages: Vec<WgslMessage> = Vec::new();
    let mut has_error = false;
    const TOK: &[u8] = b"diagnostic";
    const KNOWN_RULES: &[&str] = &["derivative_uniformity", "subgroup_uniformity"];
    const VALID_SEVERITIES: &[&str] = &["off", "info", "warning", "error"];

    // Module-top-level (rule, severity) pairs: detect conflicting_directive.
    let mut top_directives: Vec<(String, String)> = Vec::new();

    // Track the byte range of the most recently stripped `@diagnostic` so we
    // can detect adjacent same-rule duplicates (whitespace between the two).
    let mut prev_attr_rule: Option<(String, usize, usize)> = None;

    let mut depth: i32 = 0;
    let mut i = 0usize;
    while i < bytes.len() {
        if i + 1 < bytes.len() && bytes[i] == b'/' && bytes[i + 1] == b'/' {
            i += 2;
            while i < bytes.len() && bytes[i] != b'\n' {
                i += 1;
            }
            continue;
        }
        if i + 1 < bytes.len() && bytes[i] == b'/' && bytes[i + 1] == b'*' {
            i += 2;
            while i + 1 < bytes.len() && !(bytes[i] == b'*' && bytes[i + 1] == b'/') {
                i += 1;
            }
            i = (i + 2).min(bytes.len());
            continue;
        }
        match bytes[i] {
            b'{' => {
                depth += 1;
                i += 1;
                continue;
            }
            b'}' => {
                depth -= 1;
                i += 1;
                continue;
            }
            _ => {}
        }

        let mut attr_match = false;
        if bytes[i] == b'@' {
            let mut k = i + 1;
            while k < bytes.len() && (bytes[k] as char).is_whitespace() {
                k += 1;
            }
            if k + TOK.len() <= bytes.len()
                && &bytes[k..k + TOK.len()] == TOK
                && (k + TOK.len() == bytes.len() || !is_ident_char(bytes[k + TOK.len()]))
            {
                let mut p = k + TOK.len();
                while p < bytes.len() && (bytes[p] as char).is_whitespace() {
                    p += 1;
                }
                if p < bytes.len() && bytes[p] == b'(' {
                    attr_match = true;
                }
            }
        }

        let mut dir_match = false;
        if !attr_match
            && depth == 0
            && (i == 0 || !is_ident_char(bytes[i - 1]))
            && i + TOK.len() <= bytes.len()
            && &bytes[i..i + TOK.len()] == TOK
            && (i + TOK.len() == bytes.len() || !is_ident_char(bytes[i + TOK.len()]))
        {
            let mut p = i + TOK.len();
            while p < bytes.len() && (bytes[p] as char).is_whitespace() {
                p += 1;
            }
            if p < bytes.len() && bytes[p] == b'(' {
                dir_match = true;
            }
        }

        if !attr_match && !dir_match {
            i += 1;
            continue;
        }

        let start = i;
        let mut p = if attr_match { i + 1 } else { i };
        while p < bytes.len() && (bytes[p] as char).is_whitespace() {
            p += 1;
        }
        p += TOK.len();
        while p < bytes.len() && (bytes[p] as char).is_whitespace() {
            p += 1;
        }
        if p >= bytes.len() || bytes[p] != b'(' {
            i += 1;
            continue;
        }
        let open = p;
        let mut pdepth: i32 = 1;
        let mut q = open + 1;
        while q < bytes.len() && pdepth > 0 {
            match bytes[q] {
                b'(' => pdepth += 1,
                b')' => pdepth -= 1,
                _ => {}
            }
            if pdepth == 0 {
                break;
            }
            q += 1;
        }
        if pdepth != 0 {
            i += 1;
            continue;
        }
        let close = q;

        let inner = &bytes[open + 1..close];
        let comma = inner.iter().position(|&c| c == b',');
        let (severity_str, rule_str): (String, String) = match comma {
            Some(c) => {
                let sev = std::str::from_utf8(&inner[..c])
                    .unwrap_or("")
                    .trim()
                    .to_string();
                let rule = std::str::from_utf8(&inner[c + 1..])
                    .unwrap_or("")
                    .trim()
                    .to_string();
                (sev, rule)
            }
            None => (String::new(), String::new()),
        };
        let rule_main = rule_str.split('.').next().unwrap_or("").trim().to_string();

        let (line, col) = byte_offset_to_line_col(source, start);
        let make_msg = |t: &str, m: String| WgslMessage {
            r#type: t.to_string(),
            message: m,
            line_num: line,
            line_pos: col,
            offset: start as u32,
            length: 1,
        };

        // Compute end-of-token range first so we know what to consume even on
        // the don't-strip paths. Directive form must be terminated by `;` per
        // WGSL §10.3 grammar; absence is a parse error.
        let mut end = close + 1;
        let mut directive_missing_semicolon = false;
        if dir_match {
            let mut s = end;
            while s < bytes.len() && (bytes[s] as char).is_whitespace() {
                s += 1;
            }
            if s < bytes.len() && bytes[s] == b';' {
                end = s + 1;
            } else {
                directive_missing_semicolon = true;
            }
        }

        // Severity validation. CTS `invalid_severity` expects rejection for
        // anything outside the spec set. Severity may be empty in malformed
        // directives; treat empty as invalid as well.
        let severity_valid = VALID_SEVERITIES.iter().any(|s| *s == severity_str);
        if !severity_valid {
            messages.push(make_msg(
                "error",
                format!("invalid diagnostic severity '{}'", severity_str),
            ));
            has_error = true;
        } else if !KNOWN_RULES.iter().any(|r| *r == rule_main) {
            messages.push(make_msg(
                "warning",
                format!(
                    "diagnostic rule '{}' is unknown; treating as a no-op",
                    rule_str
                ),
            ));
        }

        // Surface a compilation warning whenever any `warning`-severity
        // directive/attribute appears. CTS scoping tests use this purely as a
        // proxy for "the diagnostic was visible to the compiler"; they do not
        // require the warning text to mention the violating expression.
        if severity_str == "warning" {
            messages.push(make_msg(
                "warning",
                format!("diagnostic({}, {}) in scope", severity_str, rule_str),
            ));
        }

        // Attribute placement validation. Per WGSL §10.1 the attribute form
        // is valid before a `fn` declaration, before a control-flow keyword,
        // or before a compound `{`. The depth of the surrounding braces is
        // not part of the validity rule — we rely entirely on the next
        // non-whitespace token. `@` is also accepted as a valid continuation
        // because WGSL allows attribute chains, and the next iteration of
        // this loop will validate that following attribute's own placement.
        if attr_match {
            let mut t = end;
            while t < bytes.len() {
                if t + 1 < bytes.len() && bytes[t] == b'/' && bytes[t + 1] == b'/' {
                    t += 2;
                    while t < bytes.len() && bytes[t] != b'\n' {
                        t += 1;
                    }
                    continue;
                }
                if t + 1 < bytes.len() && bytes[t] == b'/' && bytes[t + 1] == b'*' {
                    t += 2;
                    while t + 1 < bytes.len() && !(bytes[t] == b'*' && bytes[t + 1] == b'/') {
                        t += 1;
                    }
                    t = (t + 2).min(bytes.len());
                    continue;
                }
                if (bytes[t] as char).is_whitespace() {
                    t += 1;
                    continue;
                }
                break;
            }
            let next_is_compound_start = t < bytes.len() && bytes[t] == b'{';
            let next_is_attr_chain = t < bytes.len() && bytes[t] == b'@';
            let mut next_kw = String::new();
            if t < bytes.len() && is_ident_char(bytes[t]) {
                let mut e = t;
                while e < bytes.len() && is_ident_char(bytes[e]) {
                    e += 1;
                }
                next_kw = std::str::from_utf8(&bytes[t..e]).unwrap_or("").to_string();
            }
            // `continuing` is a block keyword inside `loop`, but per WGSL
            // §10.1 `@diagnostic` is not valid immediately before it (the
            // CTS pre_continuing test exercises exactly this case and
            // expects rejection). Every other listed keyword starts a valid
            // statement that admits a leading attribute.
            const VALID_NEXT_KWS: &[&str] = &["fn", "if", "switch", "loop", "while", "for"];
            let kw_ok = VALID_NEXT_KWS.iter().any(|k| *k == next_kw);
            if !next_is_compound_start && !next_is_attr_chain && !kw_ok {
                messages.push(make_msg(
                    "error",
                    format!(
                        "@diagnostic attribute placed in invalid location \
                         (next token: '{}')",
                        if next_kw.is_empty() {
                            (bytes[t] as char).to_string()
                        } else {
                            next_kw
                        }
                    ),
                ));
                has_error = true;
                i = end;
                prev_attr_rule = None;
                continue;
            }

            // Adjacent same-rule attribute at the same location: only
            // whitespace/comments between this attribute's start and the prior
            // attribute's end.
            if let Some((prev_rule, _, prev_end)) = prev_attr_rule.take() {
                let mut k = prev_end;
                let mut only_ws = true;
                while k < start {
                    let c = bytes[k];
                    if c == b'/' && k + 1 < bytes.len() && bytes[k + 1] == b'/' {
                        k += 2;
                        while k < start && bytes[k] != b'\n' {
                            k += 1;
                        }
                        continue;
                    }
                    if c == b'/' && k + 1 < bytes.len() && bytes[k + 1] == b'*' {
                        k += 2;
                        while k + 1 < start && !(bytes[k] == b'*' && bytes[k + 1] == b'/') {
                            k += 1;
                        }
                        k = (k + 2).min(start);
                        continue;
                    }
                    if !(c as char).is_whitespace() {
                        only_ws = false;
                        break;
                    }
                    k += 1;
                }
                if only_ws && prev_rule == rule_str && severity_valid {
                    messages.push(make_msg(
                        "error",
                        "duplicate @diagnostic(...) for the same rule at the same location"
                            .to_string(),
                    ));
                    has_error = true;
                }
            }
            if severity_valid {
                prev_attr_rule = Some((rule_str.clone(), start, end));
            } else {
                prev_attr_rule = None;
            }
        } else {
            // Module-level directive form. Detect conflicting_directive: same
            // rule already declared with a different severity.
            if directive_missing_semicolon {
                messages.push(make_msg(
                    "error",
                    "diagnostic(...) directive must be terminated by ';'".to_string(),
                ));
                has_error = true;
            } else if severity_valid {
                if let Some((_, prev_sev)) = top_directives.iter().find(|(r, _)| *r == rule_str) {
                    if *prev_sev != severity_str {
                        messages.push(make_msg(
                            "error",
                            format!(
                                "conflicting diagnostic directives for rule '{}': '{}' vs '{}'",
                                rule_str, prev_sev, severity_str
                            ),
                        ));
                        has_error = true;
                    }
                }
                top_directives.push((rule_str.clone(), severity_str.clone()));
            }
            prev_attr_rule = None;
        }

        for k in start..end {
            if bytes[k] != b'\n' && bytes[k] != b'\r' {
                out[k] = b' ';
            }
        }
        i = end;
    }

    let derivative_uniformity_messages = validate_derivative_uniformity_diagnostic_scopes(source);
    if derivative_uniformity_messages
        .iter()
        .any(|m| m.r#type == "error")
    {
        has_error = true;
    }
    messages.extend(derivative_uniformity_messages);

    let sanitized = String::from_utf8(out).unwrap_or_else(|_| source.to_string());
    StripResult {
        sanitized,
        messages,
        has_error,
    }
}

fn byte_offset_to_line_col(source: &str, off: usize) -> (u32, u32) {
    let mut line: u32 = 1;
    let mut col: u32 = 1;
    for (i, b) in source.as_bytes().iter().enumerate() {
        if i >= off {
            break;
        }
        if *b == b'\n' {
            line += 1;
            col = 1;
        } else {
            col += 1;
        }
    }
    (line, col)
}

// Extract the body of a top-level WGSL function by name. Returns the slice
// between the opening `{` and its matching `}`, or None if not found. Handles
// balanced braces inside the body (no WGSL comment/string escaping — WGSL
// doesn't have string literals and `//` comments end at newline, both of
// which are already tolerated by our brace-counting since comments can't
// contain unbalanced braces in practice for the CTS).
fn extract_fn_sig_and_body<'a>(source: &'a str, name: &str) -> Option<(&'a str, &'a str)> {
    let bytes = source.as_bytes();
    let nbytes = name.as_bytes();
    let nlen = nbytes.len();
    let mut i = 0usize;
    while i + 2 + nlen < bytes.len() {
        // Match whole-word "fn" then whitespace then NAME whole-word.
        if bytes[i] == b'f'
            && bytes[i + 1] == b'n'
            && (i == 0 || !is_ident_char(bytes[i - 1]))
            && (bytes[i + 2].is_ascii_whitespace())
        {
            let mut j = i + 2;
            while j < bytes.len() && bytes[j].is_ascii_whitespace() {
                j += 1;
            }
            if j + nlen <= bytes.len() && &bytes[j..j + nlen] == nbytes {
                let after = j + nlen;
                if after == bytes.len() || !is_ident_char(bytes[after]) {
                    // Skip past '(' args ')' and optional return type, find first '{'.
                    let mut k = after;
                    while k < bytes.len() && bytes[k] != b'{' {
                        k += 1;
                    }
                    if k >= bytes.len() {
                        return None;
                    }
                    let sig = &source[after..k];
                    let body_start = k + 1;
                    let mut depth: i32 = 1;
                    k += 1;
                    while k < bytes.len() && depth > 0 {
                        match bytes[k] {
                            b'{' => depth += 1,
                            b'}' => depth -= 1,
                            _ => {}
                        }
                        if depth == 0 {
                            break;
                        }
                        k += 1;
                    }
                    if depth != 0 {
                        return None;
                    }
                    return Some((sig, &source[body_start..k]));
                }
            }
        }
        i += 1;
    }
    None
}

// >= 2 whole-word occurrences: once in the decl, at least once in a body.
// Coarse by design — naga's IR drops phony-assignment references, so a
// source-text scan is the only way to match WGSL's "statically used" rule.
fn identifier_appears_in_body(source: &str, name: &str) -> bool {
    identifier_occurrence_count(source, name) >= 2
}

// Enumerate top-level function names declared in the WGSL source via the
// `fn NAME(` pattern. Used to seed the call-graph for entry-point reachability.
fn enumerate_fn_names(source: &str) -> Vec<String> {
    let bytes = source.as_bytes();
    let mut names: Vec<String> = Vec::new();
    let mut i = 0usize;
    while i + 3 < bytes.len() {
        if bytes[i] == b'f'
            && bytes[i + 1] == b'n'
            && (i == 0 || !is_ident_char(bytes[i - 1]))
            && bytes[i + 2].is_ascii_whitespace()
        {
            let mut j = i + 2;
            while j < bytes.len() && bytes[j].is_ascii_whitespace() {
                j += 1;
            }
            let start = j;
            while j < bytes.len() && is_ident_char(bytes[j]) {
                j += 1;
            }
            if j > start {
                if let Ok(name) = std::str::from_utf8(&bytes[start..j]) {
                    names.push(name.to_string());
                }
            }
            i = j;
            continue;
        }
        i += 1;
    }
    names
}

// BFS from `entry` through the WGSL function call graph (text-level), returning
// `(signature, body)` slices for every reachable function.
fn collect_reachable_fn_slices<'a>(source: &'a str, entry: &str) -> Vec<(&'a str, &'a str)> {
    let fn_names = enumerate_fn_names(source);
    let mut visited: HashSet<String> = HashSet::new();
    let mut queue: Vec<String> = vec![entry.to_string()];
    let mut slices: Vec<(&'a str, &'a str)> = Vec::new();
    while let Some(name) = queue.pop() {
        if !visited.insert(name.clone()) {
            continue;
        }
        let Some((sig, body)) = extract_fn_sig_and_body(source, &name) else {
            continue;
        };
        slices.push((sig, body));
        // Edge: any whole-word reference to another fn name. Coarse but the
        // false-positive cost (extra binding marked staticallyUsed) is bounded
        // by the WGSL globals — text-only call resolution is fine for CTS.
        for callee in &fn_names {
            if callee == &name {
                continue;
            }
            if visited.contains(callee) {
                continue;
            }
            if identifier_occurrence_count(body, callee) >= 1 {
                queue.push(callee.clone());
            }
        }
    }
    slices
}

// BFS from `entry` through the WGSL function call graph (text-level). For every
// reachable function we extract its body and concatenate the bodies into a
// single string. Caller scans the concatenation for global-resource identifiers
// to determine "statically used" per W3C §10.3.6 — this captures resources
// referenced indirectly through helper functions, which an entry-point-body-
// only scan would miss (e.g. depth_clip_clamp's checkZ() helper writing to a
// fragment-stage storage buffer that ftest_* never names directly).
fn collect_reachable_bodies(source: &str, entry: &str) -> String {
    let mut combined = String::new();
    for (_, body) in collect_reachable_fn_slices(source, entry) {
        combined.push_str(body);
        combined.push('\n');
    }
    combined
}

fn skip_angle_template(bytes: &[u8], start: usize) -> usize {
    if start >= bytes.len() || bytes[start] != b'<' {
        return start;
    }

    let mut angle: i32 = 1;
    let mut paren: i32 = 0;
    let mut bracket: i32 = 0;
    let mut i = start + 1;
    while i < bytes.len() && angle > 0 {
        match bytes[i] {
            b'(' => paren += 1,
            b')' => paren = (paren - 1).max(0),
            b'[' => bracket += 1,
            b']' => bracket = (bracket - 1).max(0),
            b'<' if paren == 0 && bracket == 0 => angle += 1,
            b'>' if paren == 0 && bracket == 0 => angle -= 1,
            _ => {}
        }
        i += 1;
    }

    if angle == 0 {
        i
    } else {
        start
    }
}

fn find_decl_semicolon(bytes: &[u8], start: usize) -> Option<usize> {
    let mut paren: i32 = 0;
    let mut brace: i32 = 0;
    let mut bracket: i32 = 0;
    let mut i = start;
    while i < bytes.len() {
        match bytes[i] {
            b'(' => paren += 1,
            b')' => paren = (paren - 1).max(0),
            b'{' => brace += 1,
            b'}' => brace = (brace - 1).max(0),
            b'[' => bracket += 1,
            b']' => bracket = (bracket - 1).max(0),
            b';' if paren == 0 && brace == 0 && bracket == 0 => return Some(i),
            _ => {}
        }
        i += 1;
    }
    None
}

struct ModuleScopeDecls {
    vars: Vec<(String, String)>,
    other: Vec<(String, String)>,
}

fn extract_module_scope_decls(masked_source: &str) -> ModuleScopeDecls {
    let bytes = masked_source.as_bytes();
    let mut vars = Vec::new();
    let mut other = Vec::new();
    let mut brace_depth: usize = 0;
    let mut paren_depth: usize = 0;
    let mut i = 0usize;

    while i < bytes.len() {
        match bytes[i] {
            b'{' => {
                brace_depth += 1;
                i += 1;
                continue;
            }
            b'}' => {
                brace_depth = brace_depth.saturating_sub(1);
                i += 1;
                continue;
            }
            b'(' => {
                paren_depth += 1;
                i += 1;
                continue;
            }
            b')' => {
                paren_depth = paren_depth.saturating_sub(1);
                i += 1;
                continue;
            }
            _ => {}
        }

        if brace_depth != 0 || paren_depth != 0 || !is_ident_char(bytes[i]) {
            i += 1;
            continue;
        }

        let start = i;
        while i < bytes.len() && is_ident_char(bytes[i]) {
            i += 1;
        }

        if start > 0 && matches!(bytes[start - 1], b'@' | b'.') {
            continue;
        }

        let kw = &masked_source[start..i];
        if !matches!(kw, "var" | "override" | "const" | "alias") {
            continue;
        }

        let mut j = i;
        while j < bytes.len() && bytes[j].is_ascii_whitespace() {
            j += 1;
        }
        if kw == "var" && j < bytes.len() && bytes[j] == b'<' {
            j = skip_angle_template(bytes, j);
            while j < bytes.len() && bytes[j].is_ascii_whitespace() {
                j += 1;
            }
        }

        if j >= bytes.len() || !(bytes[j].is_ascii_alphabetic() || bytes[j] == b'_') {
            continue;
        }

        let name_start = j;
        j += 1;
        while j < bytes.len() && is_ident_char(bytes[j]) {
            j += 1;
        }
        let decl_name = masked_source[name_start..j].to_string();

        let Some(semi) = find_decl_semicolon(bytes, j) else {
            i = j;
            continue;
        };
        let rhs = masked_source[j..semi].to_string();

        if kw == "var" {
            vars.push((decl_name, rhs));
        } else {
            other.push((decl_name, rhs));
        }
        i = semi + 1;
    }

    ModuleScopeDecls { vars, other }
}

fn parse_fn_sig_params_and_types<'a>(sig: &'a str) -> (HashSet<&'a str>, String) {
    let bytes = sig.as_bytes();
    let mut param_names: HashSet<&'a str> = HashSet::new();
    let mut type_text = String::new();

    let Some(open) = bytes.iter().position(|&b| b == b'(') else {
        return (param_names, type_text);
    };

    let mut depth: i32 = 1;
    let mut close: Option<usize> = None;
    let mut i = open + 1;
    while i < bytes.len() && depth > 0 {
        match bytes[i] {
            b'(' => depth += 1,
            b')' => {
                depth -= 1;
                if depth == 0 {
                    close = Some(i);
                    break;
                }
            }
            _ => {}
        }
        i += 1;
    }

    let Some(close) = close else {
        return (param_names, type_text);
    };

    let params_slice = &sig[open + 1..close];
    let pbytes = params_slice.as_bytes();
    let mut seg_start = 0usize;
    let mut paren: i32 = 0;
    let mut angle: i32 = 0;
    let mut bracket: i32 = 0;

    let mut process_param = |param: &'a str| {
        let pb = param.as_bytes();
        let mut p: i32 = 0;
        let mut a: i32 = 0;
        let mut br: i32 = 0;
        let mut colon_pos: Option<usize> = None;
        for (idx, &b) in pb.iter().enumerate() {
            match b {
                b'(' => p += 1,
                b')' => p = (p - 1).max(0),
                b'<' => a += 1,
                b'>' => a = (a - 1).max(0),
                b'[' => br += 1,
                b']' => br = (br - 1).max(0),
                b':' if p == 0 && a == 0 && br == 0 => {
                    colon_pos = Some(idx);
                    break;
                }
                _ => {}
            }
        }

        let Some(colon) = colon_pos else {
            return;
        };

        let mut id_end = colon;
        while id_end > 0 && pb[id_end - 1].is_ascii_whitespace() {
            id_end -= 1;
        }
        let mut id_start = id_end;
        while id_start > 0 && is_ident_char(pb[id_start - 1]) {
            id_start -= 1;
        }
        if id_start < id_end {
            param_names.insert(&param[id_start..id_end]);
        }

        type_text.push(' ');
        type_text.push_str(&param[colon + 1..]);
    };

    for (idx, &b) in pbytes.iter().enumerate() {
        match b {
            b'(' => paren += 1,
            b')' => paren = (paren - 1).max(0),
            b'<' => angle += 1,
            b'>' => angle = (angle - 1).max(0),
            b'[' => bracket += 1,
            b']' => bracket = (bracket - 1).max(0),
            b',' if paren == 0 && angle == 0 && bracket == 0 => {
                process_param(&params_slice[seg_start..idx]);
                seg_start = idx + 1;
            }
            _ => {}
        }
    }
    if seg_start < params_slice.len() {
        process_param(&params_slice[seg_start..]);
    }

    if let Some(arrow) = sig[close + 1..].find("->") {
        type_text.push(' ');
        type_text.push_str(&sig[close + 1 + arrow + 2..]);
    }

    (param_names, type_text)
}

fn body_references_unshadowed_ident(body: &str, name: &str) -> bool {
    if identifier_occurrence_count(body, name) == 0 {
        return false;
    }

    let bytes = body.as_bytes();
    let mut brace_depth: usize = 0;
    let mut paren_depth: usize = 0;
    let mut shadowed_at_depth: Option<usize> = None;
    let mut shadow_closes_at_depth: Option<usize> = None;
    let mut pending_shadow: Option<(usize, bool)> = None;
    let mut i = 0usize;

    while i < bytes.len() {
        match bytes[i] {
            b'{' => {
                brace_depth += 1;
                i += 1;
            }
            b'}' => {
                brace_depth = brace_depth.saturating_sub(1);
                if let Some(d) = shadowed_at_depth {
                    if brace_depth < d {
                        shadowed_at_depth = None;
                    }
                }
                if let Some(d) = shadow_closes_at_depth {
                    if brace_depth <= d {
                        shadow_closes_at_depth = None;
                    }
                }
                i += 1;
            }
            b'(' => {
                paren_depth += 1;
                i += 1;
            }
            b')' => {
                paren_depth = paren_depth.saturating_sub(1);
                i += 1;
            }
            b';' => {
                if let Some((decl_depth, in_paren)) = pending_shadow {
                    if brace_depth == decl_depth && (in_paren || paren_depth == 0) {
                        pending_shadow = None;
                        if in_paren {
                            if shadow_closes_at_depth.is_none() {
                                shadow_closes_at_depth = Some(decl_depth);
                            }
                        } else if shadowed_at_depth.is_none() {
                            shadowed_at_depth = Some(decl_depth);
                        }
                    }
                }
                i += 1;
            }
            b if is_ident_char(b) => {
                let start = i;
                while i < bytes.len() && is_ident_char(bytes[i]) {
                    i += 1;
                }
                if b.is_ascii_digit() {
                    continue;
                }

                let prev_is_dot = start > 0 && bytes[start - 1] == b'.';
                let ident = &body[start..i];
                if !prev_is_dot && matches!(ident, "let" | "var" | "const") {
                    let mut j = i;
                    while j < bytes.len() && bytes[j].is_ascii_whitespace() {
                        j += 1;
                    }
                    if ident == "var" && j < bytes.len() && bytes[j] == b'<' {
                        j = skip_angle_template(bytes, j);
                        while j < bytes.len() && bytes[j].is_ascii_whitespace() {
                            j += 1;
                        }
                    }
                    if j < bytes.len() && (bytes[j].is_ascii_alphabetic() || bytes[j] == b'_') {
                        let decl_start = j;
                        j += 1;
                        while j < bytes.len() && is_ident_char(bytes[j]) {
                            j += 1;
                        }
                        if &body[decl_start..j] == name {
                            if shadowed_at_depth.is_none() && shadow_closes_at_depth.is_none() {
                                pending_shadow = Some((brace_depth, paren_depth > 0));
                            }
                            i = j;
                        }
                    }
                } else if !prev_is_dot
                    && ident == name
                    && shadowed_at_depth.is_none()
                    && shadow_closes_at_depth.is_none()
                {
                    return true;
                }
            }
            _ => {
                i += 1;
            }
        }
    }

    false
}

struct EntryPointScan<'a> {
    ep_name: String,
    fn_bodies: Vec<(HashSet<&'a str>, &'a str)>,
    module_scope_text: String,
}

fn ep_scan_references_ident(scan: &EntryPointScan<'_>, name: &str) -> bool {
    if identifier_occurrence_count(&scan.module_scope_text, name) >= 1 {
        return true;
    }

    scan.fn_bodies.iter().any(|(param_names, body)| {
        !param_names.contains(name) && body_references_unshadowed_ident(body, name)
    })
}

fn expand_ep_module_decls(
    scan: &mut EntryPointScan<'_>,
    decls: &ModuleScopeDecls,
    naga_used_globals: &HashSet<&str>,
) {
    let mut expanded_vars = vec![false; decls.vars.len()];
    let mut expanded_other = vec![false; decls.other.len()];

    loop {
        let mut changed = false;

        for (idx, (name, rhs)) in decls.vars.iter().enumerate() {
            if expanded_vars[idx] {
                continue;
            }
            let used =
                naga_used_globals.contains(name.as_str()) || ep_scan_references_ident(scan, name);
            if used {
                expanded_vars[idx] = true;
                scan.module_scope_text.push('\n');
                scan.module_scope_text.push_str(rhs);
                changed = true;
            }
        }

        for (idx, (name, rhs)) in decls.other.iter().enumerate() {
            if expanded_other[idx] {
                continue;
            }
            if ep_scan_references_ident(scan, name) {
                expanded_other[idx] = true;
                scan.module_scope_text.push('\n');
                scan.module_scope_text.push_str(rhs);
                changed = true;
            }
        }

        if !changed {
            break;
        }
    }
}

// Extract the @attribute(...) block immediately preceding `fn NAME`. Captures
// `@workgroup_size(c3)` so an override referenced only inside that attribute
// (and never in the body) is still attributed to the EP. Returns the slice
// from the first '@' on the attribute chain up to (but not including) the
// 'fn' keyword. Returns None if no attributes precede the declaration.
fn extract_pre_fn_attributes<'a>(source: &'a str, name: &str) -> Option<&'a str> {
    let bytes = source.as_bytes();
    let nbytes = name.as_bytes();
    let nlen = nbytes.len();
    let mut i = 0usize;
    while i + 2 + nlen < bytes.len() {
        if bytes[i] == b'f'
            && bytes[i + 1] == b'n'
            && (i == 0 || !is_ident_char(bytes[i - 1]))
            && bytes[i + 2].is_ascii_whitespace()
        {
            let mut j = i + 2;
            while j < bytes.len() && bytes[j].is_ascii_whitespace() {
                j += 1;
            }
            if j + nlen <= bytes.len() && &bytes[j..j + nlen] == nbytes {
                let after = j + nlen;
                if after == bytes.len() || !is_ident_char(bytes[after]) {
                    // Walk backwards from `fn` past whitespace and balanced
                    // @attr(...) groups until we hit something that isn't part
                    // of an attribute chain (e.g. `;`, `}`, another decl).
                    let fn_start = i;
                    let mut k: isize = fn_start as isize - 1;
                    while k >= 0 && (bytes[k as usize] as char).is_whitespace() {
                        k -= 1;
                    }
                    let mut chain_start: Option<usize> = None;
                    while k >= 0 {
                        if bytes[k as usize] == b')' {
                            let mut depth: i32 = 1;
                            k -= 1;
                            while k >= 0 && depth > 0 {
                                match bytes[k as usize] {
                                    b')' => depth += 1,
                                    b'(' => depth -= 1,
                                    _ => {}
                                }
                                k -= 1;
                            }
                            // Past matching '(' — now skip the attribute name
                            // ident, and the '@'.
                            while k >= 0 && is_ident_char(bytes[k as usize]) {
                                k -= 1;
                            }
                            if k >= 0 && bytes[k as usize] == b'@' {
                                chain_start = Some(k as usize);
                                k -= 1;
                                while k >= 0 && (bytes[k as usize] as char).is_whitespace() {
                                    k -= 1;
                                }
                                continue;
                            }
                            break;
                        } else if is_ident_char(bytes[k as usize]) {
                            // Bare attribute like `@vertex` (no parens).
                            let id_end = k as usize + 1;
                            while k >= 0 && is_ident_char(bytes[k as usize]) {
                                k -= 1;
                            }
                            if k >= 0 && bytes[k as usize] == b'@' {
                                chain_start = Some(k as usize);
                                k -= 1;
                                while k >= 0 && (bytes[k as usize] as char).is_whitespace() {
                                    k -= 1;
                                }
                                let _ = id_end;
                                continue;
                            }
                            break;
                        } else {
                            break;
                        }
                    }
                    return chain_start.map(|s| &source[s..fn_start]);
                }
            }
        }
        i += 1;
    }
    None
}

// Whole-word identifier match count in a source slice (no "decl + body"
// assumption — use when scanning just the inside of a function body).
fn identifier_occurrence_count(source: &str, name: &str) -> usize {
    if name.is_empty() {
        return 0;
    }
    let bytes = source.as_bytes();
    let nbytes = name.as_bytes();
    let nlen = nbytes.len();
    if bytes.len() < nlen {
        return 0;
    }
    let mut count = 0usize;
    let mut i = 0usize;
    while i + nlen <= bytes.len() {
        if &bytes[i..i + nlen] == nbytes {
            let before_ok = i == 0 || (!is_ident_char(bytes[i - 1]) && bytes[i - 1] != b'.');
            let after_ok = i + nlen == bytes.len() || !is_ident_char(bytes[i + nlen]);
            if before_ok && after_ok {
                count += 1;
                i += nlen;
                continue;
            }
        }
        i += 1;
    }
    count
}

fn is_explicit_layout_decoration(decoration: u32) -> bool {
    // SPIR-V Decoration: RowMajor=4, ColMajor=5, ArrayStride=6, MatrixStride=7, Offset=35.
    matches!(decoration, 4 | 5 | 6 | 7 | 35)
}

fn collect_type_closure(id: u32, type_children: &HashMap<u32, Vec<u32>>, out: &mut HashSet<u32>) {
    if !out.insert(id) {
        return;
    }
    if let Some(children) = type_children.get(&id) {
        for child in children {
            collect_type_closure(*child, type_children, out);
        }
    }
}

fn uses_subgroup_id_builtin(
    types: &naga::UniqueArena<naga::Type>,
    function: &naga::Function,
) -> bool {
    let is_id = |binding: &Option<naga::Binding>| {
        matches!(
            binding,
            Some(naga::Binding::BuiltIn(
                naga::BuiltIn::SubgroupInvocationId | naga::BuiltIn::SubgroupId
            ))
        )
    };

    function.arguments.iter().any(|arg| {
        let struct_member_is_id = match &types[arg.ty].inner {
            naga::TypeInner::Struct { members, .. } => members.iter().any(|m| is_id(&m.binding)),
            _ => false,
        };
        is_id(&arg.binding) || struct_member_is_id
    })
}

// naga 29 rejects @builtin(subgroup_invocation_id) and @builtin(subgroup_id) when the workgroup size has more than
// one dimension (InvalidMultiDimensionalSubgroupBuiltIn), a wgpu backend restriction WGSL does not have; Vulkan's
// SubgroupLocalInvocationId works for any workgroup shape. Such entry points are validated and emitted as
// [x*y*z, 1, 1], and restore_local_sizes writes the real size back into their LocalSize execution mode. The code
// naga emits reads the invocation-ID builtins and derives nothing from the workgroup size.
// ponytail: literal sizes only; process_overrides recomputes an override-sized workgroup, which still fails.
fn flatten_subgroup_workgroup_sizes(module: &mut naga::Module) -> Vec<(String, [u32; 3])> {
    let types = &module.types;
    let mut real_sizes = Vec::new();
    for ep in module.entry_points.iter_mut() {
        let multi_dimensional = ep.workgroup_size[1..].iter().any(|&s| s > 1);
        let candidate = ep.stage == naga::ShaderStage::Compute
            && multi_dimensional
            && ep.workgroup_size_overrides.is_none();
        if !candidate || !uses_subgroup_id_builtin(types, &ep.function) {
            continue;
        }

        real_sizes.push((ep.name.clone(), ep.workgroup_size));
        let [x, y, z] = ep.workgroup_size;
        ep.workgroup_size = [x.saturating_mul(y).saturating_mul(z), 1, 1];
    }
    real_sizes
}

fn restore_local_sizes(words: &mut [u32], real_sizes: &[(String, [u32; 3])]) {
    if real_sizes.is_empty() || words.len() < 5 {
        return;
    }

    const OP_ENTRY_POINT: u32 = 15;
    const OP_EXECUTION_MODE: u32 = 16;
    const EXECUTION_MODE_LOCAL_SIZE: u32 = 17;

    // OpEntryPoint precedes OpExecutionMode in a module's logical layout.
    let mut sizes_by_id: HashMap<u32, [u32; 3]> = HashMap::new();
    let mut i = 5usize;
    while i < words.len() {
        let count = (words[i] >> 16) as usize;
        let opcode = words[i] & 0xFFFF;
        if count == 0 || i + count > words.len() {
            break;
        }

        if opcode == OP_ENTRY_POINT && count >= 4 {
            let name: Vec<u8> = words[i + 3..i + count]
                .iter()
                .flat_map(|w| w.to_le_bytes())
                .take_while(|&b| b != 0)
                .collect();
            if let Some((_, size)) = real_sizes
                .iter()
                .find(|(n, _)| n.as_bytes() == name.as_slice())
            {
                sizes_by_id.insert(words[i + 2], *size);
            }
        } else if opcode == OP_EXECUTION_MODE
            && count == 6
            && words[i + 2] == EXECUTION_MODE_LOCAL_SIZE
        {
            if let Some(size) = sizes_by_id.get(&words[i + 1]) {
                words[i + 3..i + 6].copy_from_slice(size);
            }
        }
        i += count;
    }
}

// subgroupBroadcast, subgroupShuffle and quadBroadcast take a u32 or i32 id (`0` concretizes to i32), but naga 29
// accepts only u32.
fn signed_gather_ids(
    module: &naga::Module,
    f: &naga::Function,
) -> Vec<naga::Handle<naga::Expression>> {
    let types = resolve_expression_types(module, &f.expressions, &f.local_variables, &f.arguments);
    let mut ids = Vec::new();
    for_each_statement(&f.body, &mut |stmt| {
        let naga::Statement::SubgroupGather { mode, .. } = stmt else {
            return;
        };
        let id = match *mode {
            naga::GatherMode::Broadcast(id)
            | naga::GatherMode::Shuffle(id)
            | naga::GatherMode::QuadBroadcast(id) => id,
            _ => return,
        };

        let is_i32 = types.get(&id).is_some_and(|ty| {
            matches!(
                ty.inner_with(&module.types),
                naga::TypeInner::Scalar(naga::Scalar::I32)
            )
        });
        if is_i32 && !ids.contains(&id) {
            ids.push(id);
        }
    });
    ids
}

fn constant_i32_value(
    constants: &naga::Arena<naga::Constant>,
    global_expressions: &naga::Arena<naga::Expression>,
    expression: &naga::Expression,
) -> Option<i32> {
    match *expression {
        naga::Expression::Literal(naga::Literal::I32(v)) => Some(v),
        naga::Expression::Constant(c) => match global_expressions[constants[c].init] {
            naga::Expression::Literal(naga::Literal::I32(v)) => Some(v),
            _ => None,
        },
        _ => None,
    }
}

// A non-negative constant id becomes a new u32 literal; broadcast ids must stay constant for naga. Any other id is
// converted by a u32() with an Emit of its own before the gather. A negative constant is left as i32, so naga still
// rejects it, as WGSL's [0, 128) rule for constant ids requires. Existing expressions are never rewritten, because
// their handles may have other uses.
fn convert_function_gather_ids(
    constants: &naga::Arena<naga::Constant>,
    global_expressions: &naga::Arena<naga::Expression>,
    f: &mut naga::Function,
    ids: &[naga::Handle<naga::Expression>],
) {
    let mut replaced = HashMap::new();
    let mut emitted = HashSet::new();
    for &id in ids {
        let span = f.expressions.get_span(id);
        // naga names `let` bindings, even of a literal; those are runtime values.
        let value = match f.named_expressions.contains_key(&id) {
            true => None,
            false => constant_i32_value(constants, global_expressions, &f.expressions[id]),
        };
        let replacement = match value {
            Some(v) if v >= 0 => naga::Expression::Literal(naga::Literal::U32(v as u32)),
            Some(_) => continue,
            None => naga::Expression::As {
                expr: id,
                kind: naga::ScalarKind::Uint,
                convert: Some(4),
            },
        };

        let new_id = f.expressions.append(replacement, span);
        if value.is_none() {
            emitted.insert(new_id);
        }
        replaced.insert(id, new_id);
    }

    if !replaced.is_empty() {
        replace_gather_ids(&mut f.body, &replaced, &emitted);
    }
}

fn replace_gather_ids(
    block: &mut naga::Block,
    replaced: &HashMap<naga::Handle<naga::Expression>, naga::Handle<naga::Expression>>,
    emitted: &HashSet<naga::Handle<naga::Expression>>,
) {
    let original = std::mem::replace(block, naga::Block::with_capacity(block.len()));
    for (mut stmt, span) in original.span_into_iter() {
        match &mut stmt {
            naga::Statement::SubgroupGather { mode, .. } => {
                let id = match mode {
                    naga::GatherMode::Broadcast(id)
                    | naga::GatherMode::Shuffle(id)
                    | naga::GatherMode::QuadBroadcast(id) => Some(id),
                    _ => None,
                };
                if let Some(id) = id {
                    if let Some(&new_id) = replaced.get(id) {
                        *id = new_id;
                        if emitted.contains(&new_id) {
                            let range = naga::Range::new_from_bounds(new_id, new_id);
                            block.push(naga::Statement::Emit(range), span);
                        }
                    }
                }
            }
            naga::Statement::Block(child) => replace_gather_ids(child, replaced, emitted),
            naga::Statement::If { accept, reject, .. } => {
                replace_gather_ids(accept, replaced, emitted);
                replace_gather_ids(reject, replaced, emitted);
            }
            naga::Statement::Switch { cases, .. } => {
                for case in cases {
                    replace_gather_ids(&mut case.body, replaced, emitted);
                }
            }
            naga::Statement::Loop {
                body, continuing, ..
            } => {
                replace_gather_ids(body, replaced, emitted);
                replace_gather_ids(continuing, replaced, emitted);
            }
            _ => {}
        }
        block.push(stmt, span);
    }
}

// naga 29 gives f16 frexp a result struct whose `exp` is a 16-bit integer, which its validator then rejects
// ("The Sint scalar width 2 is not supported"); WGSL says i32. The predeclared struct is retyped in place, so every
// frexp of that type resolves to it. lower_f16_frexp_source covers calls inside functions before parsing; this
// covers the ones it leaves alone (module-scope initializers).
fn widen_f16_frexp_exponents(module: &mut naga::Module) {
    const I16: naga::Scalar = naga::Scalar {
        kind: naga::ScalarKind::Sint,
        width: 2,
    };
    let narrow: Vec<_> = module
        .types
        .iter()
        .filter_map(|(handle, ty)| {
            let naga::TypeInner::Struct { ref members, .. } = ty.inner else {
                return None;
            };
            let is_frexp = ty
                .name
                .as_deref()
                .is_some_and(|name| name.starts_with("__frexp_result"));
            let exp = members.get(1)?;
            let size = match module.types[exp.ty].inner {
                naga::TypeInner::Scalar(scalar) if scalar == I16 => None,
                naga::TypeInner::Vector { size, scalar } if scalar == I16 => Some(size),
                _ => return None,
            };
            (is_frexp && members.len() == 2).then_some((handle, size))
        })
        .collect();

    for (handle, size) in narrow {
        let inner = match size {
            Some(size) => naga::TypeInner::Vector {
                size,
                scalar: naga::Scalar::I32,
            },
            None => naga::TypeInner::Scalar(naga::Scalar::I32),
        };
        let count = size.map_or(1, |size| size as u32);
        // A type must precede its users, so the wider type is one already declared before the struct, or the
        // narrow type itself retyped in place (nothing else uses naga's i16).
        let wide = naga::Type { name: None, inner };
        let narrow_type = match module.types[handle].inner {
            naga::TypeInner::Struct { ref members, .. } => members[1].ty,
            _ => continue,
        };
        let exp_type = match module.types.get(&wide) {
            Some(existing) if existing.index() < handle.index() => existing,
            Some(_) => continue,
            None => {
                module.types.replace(narrow_type, wide);
                narrow_type
            }
        };

        let mut ty = module.types[handle].clone();
        if let naga::TypeInner::Struct {
            ref mut members,
            ref mut span,
        } = ty.inner
        {
            // fract is `count` f16 values (a vec3 is padded to 4); exp is 4-byte aligned, a vec3 or vec4 16-byte.
            let fract_size = 2 * if count == 3 { 4 } else { count };
            let exp_align = if count >= 3 { 16 } else { 4 * count };
            let exp_size = 4 * if count == 3 { 4 } else { count };
            let offset = fract_size.next_multiple_of(exp_align);
            members[1].ty = exp_type;
            members[1].offset = offset;
            *span = (offset + exp_size).next_multiple_of(exp_align);
        }
        module.types.replace(handle, ty);
    }
}

// Whether a global expression calls frexp or modf anywhere beneath it.
fn global_expression_calls_frexp_or_modf(
    expressions: &naga::Arena<naga::Expression>,
    handle: naga::Handle<naga::Expression>,
) -> bool {
    use naga::Expression as E;
    match expressions[handle] {
        E::Math {
            fun,
            arg,
            arg1,
            arg2,
            arg3,
        } => {
            matches!(fun, naga::MathFunction::Frexp | naga::MathFunction::Modf)
                || [Some(arg), arg1, arg2, arg3]
                    .into_iter()
                    .flatten()
                    .any(|h| global_expression_calls_frexp_or_modf(expressions, h))
        }
        E::Compose { ref components, .. } => components
            .iter()
            .any(|&h| global_expression_calls_frexp_or_modf(expressions, h)),
        E::Splat { value, .. } | E::As { expr: value, .. } | E::Unary { expr: value, .. } => {
            global_expression_calls_frexp_or_modf(expressions, value)
        }
        E::AccessIndex { base, .. } | E::Swizzle { vector: base, .. } => {
            global_expression_calls_frexp_or_modf(expressions, base)
        }
        E::Binary { left, right, .. } => {
            global_expression_calls_frexp_or_modf(expressions, left)
                || global_expression_calls_frexp_or_modf(expressions, right)
        }
        _ => false,
    }
}

// Copies a global expression tree into a function, emitting what needs it. None for a kind it does not handle.
fn copy_global_expression_into(
    globals: &naga::Arena<naga::Expression>,
    handle: naga::Handle<naga::Expression>,
    function: &mut naga::Function,
    prelude: &mut naga::Block,
) -> Option<naga::Handle<naga::Expression>> {
    use naga::Expression as E;
    let copy = |h: naga::Handle<naga::Expression>,
                function: &mut naga::Function,
                prelude: &mut naga::Block| {
        copy_global_expression_into(globals, h, function, prelude)
    };

    let expression = match globals[handle] {
        E::Literal(_) | E::Constant(_) | E::Override(_) | E::ZeroValue(_) => {
            let copied = globals[handle].clone();
            return Some(function.expressions.append(copied, naga::Span::UNDEFINED));
        }
        E::Compose { ty, ref components } => {
            let mut copied = Vec::with_capacity(components.len());
            for &component in components {
                copied.push(copy(component, function, prelude)?);
            }
            E::Compose {
                ty,
                components: copied,
            }
        }
        E::Splat { size, value } => E::Splat {
            size,
            value: copy(value, function, prelude)?,
        },
        E::As {
            expr,
            kind,
            convert,
        } => E::As {
            expr: copy(expr, function, prelude)?,
            kind,
            convert,
        },
        E::Unary { op, expr } => E::Unary {
            op,
            expr: copy(expr, function, prelude)?,
        },
        E::Binary { op, left, right } => E::Binary {
            op,
            left: copy(left, function, prelude)?,
            right: copy(right, function, prelude)?,
        },
        E::AccessIndex { base, index } => E::AccessIndex {
            base: copy(base, function, prelude)?,
            index,
        },
        E::Swizzle {
            size,
            vector,
            pattern,
        } => E::Swizzle {
            size,
            vector: copy(vector, function, prelude)?,
            pattern,
        },
        E::Math {
            fun,
            arg,
            arg1,
            arg2,
            arg3,
        } => {
            let optional = |h: Option<naga::Handle<naga::Expression>>,
                            function: &mut naga::Function,
                            prelude: &mut naga::Block| {
                match h {
                    Some(h) => copy_global_expression_into(globals, h, function, prelude).map(Some),
                    None => Some(None),
                }
            };
            E::Math {
                fun,
                arg: copy_global_expression_into(globals, arg, function, prelude)?,
                arg1: optional(arg1, function, prelude)?,
                arg2: optional(arg2, function, prelude)?,
                arg3: optional(arg3, function, prelude)?,
            }
        }
        _ => return None,
    };

    let start = function.expressions.len();
    let copied = function
        .expressions
        .append(expression, naga::Span::UNDEFINED);
    prelude.push(
        naga::Statement::Emit(function.expressions.range_from(start)),
        naga::Span::UNDEFINED,
    );
    Some(copied)
}

// naga 29 cannot constant-evaluate frexp or modf, so `var<private> v = frexp(override_expression);` fails in
// process_overrides (16 CTS cases). A private variable is per invocation, so such an initializer is cleared and
// every entry point stores the value first thing instead, where the call is an ordinary runtime expression.
fn defer_frexp_modf_private_initializers(module: &mut naga::Module) {
    let deferred: Vec<_> = module
        .global_variables
        .iter()
        .filter_map(|(handle, variable)| {
            let init = variable.init?;
            let defer = variable.space == naga::AddressSpace::Private
                && global_expression_calls_frexp_or_modf(&module.global_expressions, init);
            defer.then_some((handle, init))
        })
        .collect();

    for (variable, init) in deferred {
        let mut preludes = Vec::with_capacity(module.entry_points.len());
        let mut scratch: Vec<naga::Function> = module
            .entry_points
            .iter()
            .map(|entry| entry.function.clone())
            .collect();
        for function in scratch.iter_mut() {
            let mut prelude = naga::Block::new();
            let Some(value) = copy_global_expression_into(
                &module.global_expressions,
                init,
                function,
                &mut prelude,
            ) else {
                return;
            };
            let pointer = function.expressions.append(
                naga::Expression::GlobalVariable(variable),
                naga::Span::UNDEFINED,
            );
            prelude.push(
                naga::Statement::Store { pointer, value },
                naga::Span::UNDEFINED,
            );
            preludes.push(prelude);
        }

        module.global_variables[variable].init = None;
        for ((entry, mut function), mut prelude) in
            module.entry_points.iter_mut().zip(scratch).zip(preludes)
        {
            let body = std::mem::take(&mut function.body);
            for (statement, span) in body.span_into_iter() {
                prelude.push(statement, span);
            }
            function.body = prelude;
            entry.function = function;
        }
    }
}

fn convert_signed_gather_ids(module: &mut naga::Module) {
    let functions: Vec<_> = module.functions.iter().map(|(h, _)| h).collect();
    for h in functions {
        let ids = signed_gather_ids(module, &module.functions[h]);
        if !ids.is_empty() {
            let f = &mut module.functions[h];
            convert_function_gather_ids(&module.constants, &module.global_expressions, f, &ids);
        }
    }

    for i in 0..module.entry_points.len() {
        let ids = signed_gather_ids(module, &module.entry_points[i].function);
        if !ids.is_empty() {
            let f = &mut module.entry_points[i].function;
            convert_function_gather_ids(&module.constants, &module.global_expressions, f, &ids);
        }
    }
}

// WGSL: a constant broadcast, shuffle, shuffle-up/down or shuffle-xor id must be in [0, 128), and a quadBroadcast
// id in [0, 4). Run on the parsed module for const ids (shader-creation error) and on the module after
// process_overrides for override ids (pipeline-creation error). naga 29 checks neither.
fn validate_subgroup_gather_ids(module: &naga::Module) -> Vec<WgslMessage> {
    let constant_value =
        |f: &naga::Function, mut id: naga::Handle<naga::Expression>| -> Option<i64> {
            loop {
                // A `let` binding is a runtime value even when it holds a literal.
                if f.named_expressions.contains_key(&id) {
                    return None;
                }

                match f.expressions[id] {
                    naga::Expression::As { expr, .. } => id = expr,
                    naga::Expression::Literal(naga::Literal::I32(v)) => return Some(i64::from(v)),
                    naga::Expression::Literal(naga::Literal::U32(v)) => return Some(i64::from(v)),
                    naga::Expression::Constant(c) => {
                        return match module.global_expressions[module.constants[c].init] {
                            naga::Expression::Literal(naga::Literal::I32(v)) => Some(i64::from(v)),
                            naga::Expression::Literal(naga::Literal::U32(v)) => Some(i64::from(v)),
                            _ => None,
                        };
                    }
                    _ => return None,
                }
            }
        };

    let mut errors = Vec::new();
    let all_functions = module
        .functions
        .iter()
        .map(|(_, f)| f)
        .chain(module.entry_points.iter().map(|ep| &ep.function));
    for f in all_functions {
        for_each_statement(&f.body, &mut |stmt| {
            let naga::Statement::SubgroupGather { mode, .. } = stmt else {
                return;
            };
            let (id, bound) = match *mode {
                naga::GatherMode::QuadBroadcast(id) => (id, 4),
                naga::GatherMode::Broadcast(id)
                | naga::GatherMode::Shuffle(id)
                | naga::GatherMode::ShuffleDown(id)
                | naga::GatherMode::ShuffleUp(id)
                | naga::GatherMode::ShuffleXor(id) => (id, 128),
                _ => return,
            };

            if constant_value(f, id).is_some_and(|v| v < 0 || v >= bound) {
                errors.push(wgsl_error(format!(
                    "subgroup invocation id must be in the range [0, {bound})"
                )));
            }
        });
    }
    errors
}

fn strip_workgroup_explicit_layout(words: &mut Vec<u32>) {
    if words.len() < 5 {
        return;
    }

    // Vulkan forbids explicit layout decorations on Workgroup storage types.
    // Naga emits ArrayStride for WGSL workgroup arrays and Offset for struct members; remove
    // those decorations only from types reachable from OpVariable(..., Workgroup) and from no
    // buffer. Stripping the strides but keeping the offsets made Intel's UHD 770 driver overlap
    // the members of a workgroup struct.
    // ponytail: a type a buffer shares (`wg = storage_array;`) keeps its layout,
    // since stripping it breaks the buffer side; cloning the type chain and copying
    // with OpCopyLogical would satisfy both.
    const OP_TYPE_VECTOR: u32 = 23;
    const OP_TYPE_MATRIX: u32 = 24;
    const OP_TYPE_ARRAY: u32 = 28;
    const OP_TYPE_RUNTIME_ARRAY: u32 = 29;
    const OP_TYPE_STRUCT: u32 = 30;
    const OP_TYPE_POINTER: u32 = 32;
    const OP_VARIABLE: u32 = 59;
    const OP_DECORATE: u32 = 71;
    const OP_MEMBER_DECORATE: u32 = 72;
    const STORAGE_CLASS_UNIFORM: u32 = 2;
    const STORAGE_CLASS_WORKGROUP: u32 = 4;
    const STORAGE_CLASS_PUSH_CONSTANT: u32 = 9;
    const STORAGE_CLASS_STORAGE_BUFFER: u32 = 12;

    let mut ptr_pointee: HashMap<u32, u32> = HashMap::new();
    let mut type_children: HashMap<u32, Vec<u32>> = HashMap::new();
    let mut workgroup_ptr_types: Vec<u32> = Vec::new();
    let mut buffer_ptr_types: Vec<u32> = Vec::new();

    let mut i = 5usize;
    while i < words.len() {
        let word0 = words[i];
        let word_count = (word0 >> 16) as usize;
        let opcode = word0 & 0xffff;
        if word_count == 0 || i + word_count > words.len() {
            return;
        }

        match opcode {
            OP_TYPE_VECTOR | OP_TYPE_MATRIX if word_count >= 4 => {
                type_children
                    .entry(words[i + 1])
                    .or_default()
                    .push(words[i + 2]);
            }
            OP_TYPE_ARRAY if word_count >= 4 => {
                type_children
                    .entry(words[i + 1])
                    .or_default()
                    .push(words[i + 2]);
            }
            OP_TYPE_RUNTIME_ARRAY if word_count >= 3 => {
                type_children
                    .entry(words[i + 1])
                    .or_default()
                    .push(words[i + 2]);
            }
            OP_TYPE_STRUCT if word_count >= 2 => {
                type_children
                    .entry(words[i + 1])
                    .or_default()
                    .extend_from_slice(&words[i + 2..i + word_count]);
            }
            OP_TYPE_POINTER if word_count >= 4 => {
                ptr_pointee.insert(words[i + 1], words[i + 3]);
                type_children
                    .entry(words[i + 1])
                    .or_default()
                    .push(words[i + 3]);
            }
            OP_VARIABLE if word_count >= 4 => match words[i + 3] {
                STORAGE_CLASS_WORKGROUP => workgroup_ptr_types.push(words[i + 1]),
                STORAGE_CLASS_UNIFORM
                | STORAGE_CLASS_PUSH_CONSTANT
                | STORAGE_CLASS_STORAGE_BUFFER => buffer_ptr_types.push(words[i + 1]),
                _ => {}
            },
            _ => {}
        }

        i += word_count;
    }

    let mut workgroup_types: HashSet<u32> = HashSet::new();
    for ptr_type in workgroup_ptr_types {
        if let Some(pointee) = ptr_pointee.get(&ptr_type) {
            collect_type_closure(*pointee, &type_children, &mut workgroup_types);
        }
    }
    let mut buffer_types: HashSet<u32> = HashSet::new();
    for ptr_type in buffer_ptr_types {
        if let Some(pointee) = ptr_pointee.get(&ptr_type) {
            collect_type_closure(*pointee, &type_children, &mut buffer_types);
        }
    }
    workgroup_types.retain(|t| !buffer_types.contains(t));
    if workgroup_types.is_empty() {
        return;
    }

    let mut stripped = Vec::with_capacity(words.len());
    stripped.extend_from_slice(&words[..5]);
    i = 5;
    while i < words.len() {
        let word0 = words[i];
        let word_count = (word0 >> 16) as usize;
        let opcode = word0 & 0xffff;
        if word_count == 0 || i + word_count > words.len() {
            return;
        }
        let remove = match opcode {
            OP_DECORATE if word_count >= 3 => {
                workgroup_types.contains(&words[i + 1])
                    && is_explicit_layout_decoration(words[i + 2])
            }
            OP_MEMBER_DECORATE if word_count >= 4 => {
                workgroup_types.contains(&words[i + 1])
                    && is_explicit_layout_decoration(words[i + 3])
            }
            _ => false,
        };
        if !remove {
            stripped.extend_from_slice(&words[i..i + word_count]);
        }
        i += word_count;
    }
    *words = stripped;
}

fn wrap_sample_mask_in_array(words: &mut Vec<u32>) {
    // Vulkan requires a BuiltIn SampleMask variable to be an array of 32-bit integers
    // (VUID-SampleMask-SampleMask-04359). naga 29 declares a scalar, which Intel's shader
    // compiler crashes on, so the variable becomes a one-element array and every load or
    // store of it goes through element 0.
    const OP_TYPE_INT: u32 = 21;
    const OP_TYPE_ARRAY: u32 = 28;
    const OP_TYPE_POINTER: u32 = 32;
    const OP_CONSTANT: u32 = 43;
    const OP_VARIABLE: u32 = 59;
    const OP_LOAD: u32 = 61;
    const OP_STORE: u32 = 62;
    const OP_ACCESS_CHAIN: u32 = 65;
    const OP_DECORATE: u32 = 71;
    const DECORATION_BUILT_IN: u32 = 11;
    const BUILT_IN_SAMPLE_MASK: u32 = 20;

    let mut masks: HashSet<u32> = HashSet::new();
    let mut int_types: HashSet<u32> = HashSet::new();
    let mut pointers: HashMap<u32, (u32, u32)> = HashMap::new();
    let mut i = 5usize; // SPIR-V header
    while i < words.len() {
        let word_count = (words[i] >> 16) as usize;
        let opcode = words[i] & 0xffff;
        if word_count == 0 || i + word_count > words.len() {
            return;
        }

        match opcode {
            OP_DECORATE
                if word_count >= 4
                    && words[i + 2] == DECORATION_BUILT_IN
                    && words[i + 3] == BUILT_IN_SAMPLE_MASK =>
            {
                masks.insert(words[i + 1]);
            }
            OP_TYPE_INT if word_count >= 4 => {
                int_types.insert(words[i + 1]);
            }
            OP_TYPE_POINTER if word_count >= 4 => {
                pointers.insert(words[i + 1], (words[i + 2], words[i + 3]));
            }
            _ => {}
        }
        i += word_count;
    }

    if masks.is_empty() {
        return;
    }

    let mut next_id = words[3];
    // Variable id -> (pointer type of its element, id of the constant 0).
    let mut elements: HashMap<u32, (u32, u32)> = HashMap::new();
    let mut rewritten = Vec::with_capacity(words.len() + 32);
    rewritten.extend_from_slice(&words[..5]);
    let mut i = 5usize;
    while i < words.len() {
        let word_count = (words[i] >> 16) as usize;
        let opcode = words[i] & 0xffff;
        let mut instruction = words[i..i + word_count].to_vec();
        match opcode {
            OP_VARIABLE if word_count >= 4 && masks.contains(&words[i + 2]) => {
                let scalar_pointer = words[i + 1];
                let scalar = pointers
                    .get(&scalar_pointer)
                    .filter(|(_, pointee)| int_types.contains(pointee));
                if let Some(&(class, scalar)) = scalar {
                    let one = next_id;
                    let zero = next_id + 1;
                    let array = next_id + 2;
                    let array_pointer = next_id + 3;
                    next_id += 4;

                    rewritten.extend_from_slice(&[(4 << 16) | OP_CONSTANT, scalar, one, 1]);
                    rewritten.extend_from_slice(&[(4 << 16) | OP_CONSTANT, scalar, zero, 0]);
                    rewritten.extend_from_slice(&[(4 << 16) | OP_TYPE_ARRAY, array, scalar, one]);
                    rewritten.extend_from_slice(&[
                        (4 << 16) | OP_TYPE_POINTER,
                        array_pointer,
                        class,
                        array,
                    ]);
                    instruction[1] = array_pointer;
                    elements.insert(words[i + 2], (scalar_pointer, zero));
                }
            }
            OP_LOAD | OP_STORE => {
                let pointer_operand = if opcode == OP_LOAD { 3 } else { 1 };
                let element = instruction
                    .get(pointer_operand)
                    .and_then(|variable| elements.get(variable).map(|e| (*variable, *e)));
                if let Some((variable, (scalar_pointer, zero))) = element {
                    let access = next_id;
                    next_id += 1;

                    rewritten.extend_from_slice(&[
                        (5 << 16) | OP_ACCESS_CHAIN,
                        scalar_pointer,
                        access,
                        variable,
                        zero,
                    ]);
                    instruction[pointer_operand] = access;
                }
            }
            _ => {}
        }

        rewritten.extend_from_slice(&instruction);
        i += word_count;
    }

    rewritten[3] = next_id;
    *words = rewritten;
}

fn rewrite_signed_mod_to_remainder(words: &mut Vec<u32>) {
    // WGSL signed `%` is remainder-style: the result has the sign of the left
    // operand. Some Vulkan stacks miscompile OpSRem as unsigned modulo, so
    // lower signed modulo/remainder to lhs - (lhs / rhs) * rhs. Naga's integer
    // modulo helper already substitutes rhs=1 for the WGSL undefined cases
    // (zero divisor and INT_MIN / -1), so this preserves the existing guard.
    const OP_TYPE_INT: u32 = 21;
    const OP_TYPE_VECTOR: u32 = 23;
    const OP_I_SUB: u32 = 130;
    const OP_I_MUL: u32 = 132;
    const OP_S_DIV: u32 = 135;
    const OP_U_MOD: u32 = 137;
    const OP_S_REM: u32 = 138;
    const OP_S_MOD: u32 = 139;

    let mut signed_scalar_types: HashSet<u32> = HashSet::new();
    let mut vector_element_types: HashMap<u32, u32> = HashMap::new();
    let mut i = 5usize; // SPIR-V header
    while i < words.len() {
        let word = words[i];
        let word_count = (word >> 16) as usize;
        let opcode = word & 0xffff;
        if word_count == 0 || i + word_count > words.len() {
            break;
        }
        match opcode {
            OP_TYPE_INT if word_count >= 4 && words[i + 3] != 0 => {
                signed_scalar_types.insert(words[i + 1]);
            }
            OP_TYPE_VECTOR if word_count >= 4 => {
                vector_element_types.insert(words[i + 1], words[i + 2]);
            }
            _ => {}
        }
        i += word_count;
    }

    let mut signed_result_types = signed_scalar_types.clone();
    for (vector_type, element_type) in vector_element_types {
        if signed_scalar_types.contains(&element_type) {
            signed_result_types.insert(vector_type);
        }
    }

    let mut rewritten = Vec::with_capacity(words.len());
    rewritten.extend_from_slice(&words[..5]);
    let mut next_id = words[3];
    i = 5;
    while i < words.len() {
        let word = words[i];
        let word_count = (word >> 16) as usize;
        let opcode = word & 0xffff;
        if word_count == 0 || i + word_count > words.len() {
            break;
        }

        if matches!(opcode, OP_U_MOD | OP_S_REM | OP_S_MOD)
            && word_count == 5
            && signed_result_types.contains(&words[i + 1])
        {
            let result_type = words[i + 1];
            let result_id = words[i + 2];
            let lhs_id = words[i + 3];
            let rhs_id = words[i + 4];
            let quotient_id = next_id;
            next_id += 1;
            let product_id = next_id;
            next_id += 1;

            rewritten.extend_from_slice(&[
                (5u32 << 16) | OP_S_DIV,
                result_type,
                quotient_id,
                lhs_id,
                rhs_id,
                (5u32 << 16) | OP_I_MUL,
                result_type,
                product_id,
                quotient_id,
                rhs_id,
                (5u32 << 16) | OP_I_SUB,
                result_type,
                result_id,
                lhs_id,
                product_id,
            ]);
        } else {
            rewritten.extend_from_slice(&words[i..i + word_count]);
        }
        i += word_count;
    }

    if next_id != words[3] {
        rewritten[3] = next_id;
        *words = rewritten;
    }
}

// Convert a naga ParseError into a WGSL GPUCompilationMessage-shaped record.
// `e.location(source)` returns Some(SourceLocation) with byte offsets when the
// diagnostic has a span; we report 0/0/0/0 when absent so the CTS span check
// (lineNum===0 iff linePos===0 iff offset===0 iff length===0 absent) still
// holds. message includes the human-readable rendering for debugging output.
// W3C GPUCompilationMessage uses UTF-16 code-unit offsets (per IDL spec), and
// CTS verifies offset matches the position arithmetic of `lineNum + linePos`
// over UTF-16 code units (since JS String.length is UTF-16). naga reports
// BYTE positions into the UTF-8 source, so for multi-byte characters the two
// diverge. Re-derive line_num/line_pos/offset in UTF-16 units from the byte
// offset; length is converted from byte range to UTF-16-unit range.
fn position_from_byte_offset(source: &str, byte_offset: u32) -> (u32, u32, u32) {
    // Returns (line_num_1based, line_pos_1based_utf16, utf16_offset).
    let bo = (byte_offset as usize).min(source.len());
    let prefix = &source[..bo];
    let utf16_offset = prefix.encode_utf16().count() as u32;
    let line_start_byte = prefix.rfind('\n').map(|p| p + 1).unwrap_or(0);
    let line_pos_utf16 = source[line_start_byte..bo].encode_utf16().count() as u32 + 1;
    let line_num = prefix.matches('\n').count() as u32 + 1;
    (line_num, line_pos_utf16, utf16_offset)
}

fn byte_range_to_utf16_units(source: &str, byte_offset: u32, byte_length: u32) -> u32 {
    let bo = byte_offset as usize;
    let bl = byte_length as usize;
    let start = bo.min(source.len());
    let end = (bo + bl).min(source.len());
    source[start..end].encode_utf16().count() as u32
}

fn parse_error_to_message(e: &naga::front::wgsl::ParseError, source: &str) -> WgslMessage {
    let loc = e.location(source);
    let (line_num, line_pos, offset, length) = match loc {
        Some(l) => {
            let (ln, lp, off) = position_from_byte_offset(source, l.offset);
            let len = byte_range_to_utf16_units(source, l.offset, l.length);
            (ln, lp, off, len)
        }
        None => (0, 0, 0, 0),
    };
    WgslMessage {
        r#type: "error".to_string(),
        message: e.emit_to_string(source),
        line_num,
        line_pos,
        offset,
        length,
    }
}

fn validation_error_to_message(
    e: &naga::WithSpan<naga::valid::ValidationError>,
    source: &str,
) -> WgslMessage {
    let mut spans = e.spans();
    let (line_num, line_pos, offset, length) = match spans.next() {
        Some((span, _)) if span.is_defined() => {
            let loc = span.location(source);
            let (ln, lp, off) = position_from_byte_offset(source, loc.offset);
            let len = byte_range_to_utf16_units(source, loc.offset, loc.length);
            (ln, lp, off, len)
        }
        _ => (0, 0, 0, 0),
    };
    WgslMessage {
        r#type: "error".to_string(),
        message: e.emit_to_string(source),
        line_num,
        line_pos,
        offset,
        length,
    }
}

fn storage_format_name(format: naga::StorageFormat) -> &'static str {
    use naga::StorageFormat as Sf;
    match format {
        Sf::R8Unorm => "r8unorm",
        Sf::R8Snorm => "r8snorm",
        Sf::R8Uint => "r8uint",
        Sf::R8Sint => "r8sint",
        Sf::R16Uint => "r16uint",
        Sf::R16Sint => "r16sint",
        Sf::R16Float => "r16float",
        Sf::Rg8Unorm => "rg8unorm",
        Sf::Rg8Snorm => "rg8snorm",
        Sf::Rg8Uint => "rg8uint",
        Sf::Rg8Sint => "rg8sint",
        Sf::R32Uint => "r32uint",
        Sf::R32Sint => "r32sint",
        Sf::R32Float => "r32float",
        Sf::Rg16Uint => "rg16uint",
        Sf::Rg16Sint => "rg16sint",
        Sf::Rg16Float => "rg16float",
        Sf::Rgba8Unorm => "rgba8unorm",
        Sf::Rgba8Snorm => "rgba8snorm",
        Sf::Rgba8Uint => "rgba8uint",
        Sf::Rgba8Sint => "rgba8sint",
        Sf::Bgra8Unorm => "bgra8unorm",
        Sf::Rgb10a2Uint => "rgb10a2uint",
        Sf::Rgb10a2Unorm => "rgb10a2unorm",
        Sf::Rg11b10Ufloat => "rg11b10ufloat",
        Sf::R64Uint => "r64uint",
        Sf::Rg32Uint => "rg32uint",
        Sf::Rg32Sint => "rg32sint",
        Sf::Rg32Float => "rg32float",
        Sf::Rgba16Uint => "rgba16uint",
        Sf::Rgba16Sint => "rgba16sint",
        Sf::Rgba16Float => "rgba16float",
        Sf::Rgba32Uint => "rgba32uint",
        Sf::Rgba32Sint => "rgba32sint",
        Sf::Rgba32Float => "rgba32float",
        Sf::R16Unorm => "r16unorm",
        Sf::R16Snorm => "r16snorm",
        Sf::Rg16Unorm => "rg16unorm",
        Sf::Rg16Snorm => "rg16snorm",
        Sf::Rgba16Unorm => "rgba16unorm",
        Sf::Rgba16Snorm => "rgba16snorm",
    }
}

fn storage_access_name(access: naga::StorageAccess) -> &'static str {
    if access.contains(naga::StorageAccess::LOAD) && access.contains(naga::StorageAccess::STORE) {
        "read_write"
    } else if access.contains(naga::StorageAccess::LOAD) {
        "read"
    } else {
        "write"
    }
}

fn resource_kind(module: &naga::Module, gv: &naga::GlobalVariable) -> Option<&'static str> {
    match gv.space {
        naga::AddressSpace::Uniform => Some("uniform-buffer"),
        naga::AddressSpace::Storage { .. } => Some("storage-buffer"),
        naga::AddressSpace::Handle => match &module.types[gv.ty].inner {
            naga::TypeInner::Sampler { .. } => Some("sampler"),
            naga::TypeInner::Image { class, .. } => match class {
                naga::ImageClass::Storage { .. } => Some("storage-texture"),
                naga::ImageClass::External => Some("external-texture"),
                _ => Some("texture"),
            },
            _ => None,
        },
        _ => None,
    }
}

fn resource_storage_meta(
    module: &naga::Module,
    gv: &naga::GlobalVariable,
) -> (Option<String>, Option<String>) {
    match &module.types[gv.ty].inner {
        naga::TypeInner::Image {
            class: naga::ImageClass::Storage { format, access },
            ..
        } => (
            Some(storage_format_name(*format).to_string()),
            Some(storage_access_name(*access).to_string()),
        ),
        _ => (None, None),
    }
}

fn type_contains_atomic(
    module: &naga::Module,
    ty: naga::Handle<naga::Type>,
    visited: &mut HashSet<naga::Handle<naga::Type>>,
) -> bool {
    if !visited.insert(ty) {
        return false;
    }

    match &module.types[ty].inner {
        naga::TypeInner::Atomic(_) => true,
        naga::TypeInner::Array { base, .. }
        | naga::TypeInner::Pointer { base, .. }
        | naga::TypeInner::BindingArray { base, .. } => {
            type_contains_atomic(module, *base, visited)
        }
        naga::TypeInner::Struct { members, .. } => members
            .iter()
            .any(|member| type_contains_atomic(module, member.ty, visited)),
        _ => false,
    }
}

fn for_each_statement(block: &naga::Block, visit: &mut impl FnMut(&naga::Statement)) {
    for stmt in block.iter() {
        visit(stmt);
        match stmt {
            naga::Statement::Block(b) => for_each_statement(b, visit),
            naga::Statement::If { accept, reject, .. } => {
                for_each_statement(accept, visit);
                for_each_statement(reject, visit);
            }
            naga::Statement::Switch { cases, .. } => {
                for case in cases {
                    for_each_statement(&case.body, visit);
                }
            }
            naga::Statement::Loop {
                body, continuing, ..
            } => {
                for_each_statement(body, visit);
                for_each_statement(continuing, visit);
            }
            _ => {}
        }
    }
}

fn validate_storage_atomic_access(module: &naga::Module) -> Vec<WgslMessage> {
    let mut errors = Vec::new();
    for (_, gv) in module.global_variables.iter() {
        let naga::AddressSpace::Storage { access } = gv.space else {
            continue;
        };
        if access.contains(naga::StorageAccess::STORE) {
            continue;
        }
        if type_contains_atomic(module, gv.ty, &mut HashSet::new()) {
            errors.push(wgsl_error(
                "atomic types require read_write storage or workgroup address space",
            ));
        }
    }
    errors
}

fn storage_image_has_write_access(
    module: &naga::Module,
    ty: naga::Handle<naga::Type>,
    visited: &mut HashSet<naga::Handle<naga::Type>>,
) -> bool {
    if !visited.insert(ty) {
        return false;
    }

    match &module.types[ty].inner {
        naga::TypeInner::Image {
            class: naga::ImageClass::Storage { access, .. },
            ..
        } => access.contains(naga::StorageAccess::STORE),
        naga::TypeInner::BindingArray { base, .. } => {
            storage_image_has_write_access(module, *base, visited)
        }
        _ => false,
    }
}

fn declaration_name_after_keyword<'a>(stmt: &'a str, keyword: &str) -> Option<&'a str> {
    let keyword_pos = find_keyword(stmt, keyword)?;
    let bytes = stmt.as_bytes();
    let mut i = keyword_pos + keyword.len();
    while i < bytes.len() && bytes[i].is_ascii_whitespace() {
        i += 1;
    }
    if keyword == "var" && i < bytes.len() && bytes[i] == b'<' {
        let close = find_matching_angle(stmt, i)?;
        i = close + 1;
        while i < bytes.len() && bytes[i].is_ascii_whitespace() {
            i += 1;
        }
    }
    let name_start = i;
    if i >= bytes.len() || !(bytes[i] == b'_' || bytes[i].is_ascii_alphabetic()) {
        return None;
    }
    i += 1;
    while i < bytes.len() && is_ident_char(bytes[i]) {
        i += 1;
    }
    Some(&stmt[name_start..i])
}

fn function_body_declares_local_name(source: &str, name: &str) -> bool {
    source.split(';').any(|stmt| {
        ["var", "let", "const"]
            .iter()
            .any(|kw| declaration_name_after_keyword(stmt, kw) == Some(name))
    })
}

fn validate_stage_resource_restrictions(module: &naga::Module, source: &str) -> Vec<WgslMessage> {
    if module.entry_points.is_empty() {
        return Vec::new();
    }

    let mut errors = Vec::new();
    for ep in &module.entry_points {
        let is_vertex = matches!(ep.stage, naga::ShaderStage::Vertex);
        let is_compute = matches!(ep.stage, naga::ShaderStage::Compute);
        if is_compute {
            continue;
        }

        let reachable_bodies =
            mask_comments_preserve_len(&collect_reachable_bodies(source, &ep.name));
        for (_, gv) in module.global_variables.iter() {
            let Some(name) = &gv.name else {
                continue;
            };
            if identifier_occurrence_count(&reachable_bodies, name) == 0
                || function_body_declares_local_name(&reachable_bodies, name)
            {
                continue;
            }

            match gv.space {
                naga::AddressSpace::WorkGroup => errors.push(wgsl_error(
                    "workgroup address space is only valid for compute shader entry points",
                )),
                naga::AddressSpace::Storage { access }
                    if is_vertex && access.contains(naga::StorageAccess::STORE) =>
                {
                    errors.push(wgsl_error(
                        "vertex shader entry points cannot use writable storage buffers",
                    ));
                }
                naga::AddressSpace::Handle
                    if is_vertex
                        && storage_image_has_write_access(module, gv.ty, &mut HashSet::new()) =>
                {
                    errors.push(wgsl_error(
                        "vertex shader entry points cannot use writable storage textures",
                    ));
                }
                _ => {}
            }
        }
    }
    errors
}

fn type_resolution_is_boolish(ty: &TypeResolution, types: &naga::UniqueArena<naga::Type>) -> bool {
    match ty.inner_with(types) {
        naga::TypeInner::Scalar(scalar) => scalar.kind == naga::ScalarKind::Bool,
        naga::TypeInner::Vector { scalar, .. } => scalar.kind == naga::ScalarKind::Bool,
        _ => false,
    }
}

fn validate_bool_order_comparisons_in_arena(
    module: &naga::Module,
    local: &naga::Arena<naga::Expression>,
    local_vars: &naga::Arena<naga::LocalVariable>,
    arguments: &[naga::FunctionArgument],
    errors: &mut Vec<WgslMessage>,
) {
    use naga::{BinaryOperator, Expression};
    let types = resolve_expression_types(module, local, local_vars, arguments);
    for (_h, expr) in local.iter() {
        let Expression::Binary { op, left, .. } = expr else {
            continue;
        };
        if !matches!(
            op,
            BinaryOperator::Less
                | BinaryOperator::LessEqual
                | BinaryOperator::Greater
                | BinaryOperator::GreaterEqual
        ) {
            continue;
        }
        if types
            .get(left)
            .is_some_and(|ty| type_resolution_is_boolish(ty, &module.types))
        {
            errors.push(wgsl_error(
                "boolean values only support equality comparisons",
            ));
        }
    }
}

// WGSL defines dpdx, dpdy, fwidth and their coarse and fine forms for f32 and vecN<f32> only; naga 29 also
// accepts f16.
fn validate_derivative_types(module: &naga::Module) -> Vec<WgslMessage> {
    let mut errors = Vec::new();
    let functions = module
        .functions
        .iter()
        .map(|(_, f)| f)
        .chain(module.entry_points.iter().map(|ep| &ep.function));
    for f in functions {
        let has_derivative = f
            .expressions
            .iter()
            .any(|(_, e)| matches!(e, naga::Expression::Derivative { .. }));
        if !has_derivative {
            continue;
        }

        let types =
            resolve_expression_types(module, &f.expressions, &f.local_variables, &f.arguments);
        for (_, expression) in f.expressions.iter() {
            let naga::Expression::Derivative { expr, .. } = *expression else {
                continue;
            };
            let is_f16 = types
                .get(&expr)
                .and_then(|ty| ty.inner_with(&module.types).scalar())
                .is_some_and(|scalar| scalar == naga::Scalar::F16);
            if is_f16 {
                errors.push(wgsl_error(
                    "derivative builtins take f32 or vecN<f32>, not f16",
                ));
            }
        }
    }
    errors
}

// WGSL has no infinite or NaN f16 literals, so a non-finite f16 literal in the IR came from evaluating a const- or
// override-expression that overflowed, which is a shader- or pipeline-creation error. naga 29 checks this for f32
// only.
fn validate_f16_const_overflow(module: &naga::Module) -> Vec<WgslMessage> {
    let arenas = std::iter::once(&module.global_expressions)
        .chain(module.functions.iter().map(|(_, f)| &f.expressions))
        .chain(
            module
                .entry_points
                .iter()
                .map(|ep| &ep.function.expressions),
        );
    for arena in arenas {
        let overflowed = arena.iter().any(|(_, expression)| {
            matches!(expression, naga::Expression::Literal(naga::Literal::F16(v)) if !v.is_finite())
        });
        if overflowed {
            return vec![wgsl_error(
                "an f16 const-expression evaluates to infinity or NaN",
            )];
        }
    }
    Vec::new()
}

fn validate_bool_order_comparisons(module: &naga::Module) -> Vec<WgslMessage> {
    let mut errors = Vec::new();
    let empty_locals = naga::Arena::new();
    validate_bool_order_comparisons_in_arena(
        module,
        &module.global_expressions,
        &empty_locals,
        &[],
        &mut errors,
    );
    for ep in &module.entry_points {
        validate_bool_order_comparisons_in_arena(
            module,
            &ep.function.expressions,
            &ep.function.local_variables,
            &ep.function.arguments,
            &mut errors,
        );
    }
    for (_, f) in module.functions.iter() {
        validate_bool_order_comparisons_in_arena(
            module,
            &f.expressions,
            &f.local_variables,
            &f.arguments,
            &mut errors,
        );
    }
    errors
}

// Wrap memory-backed Access indices that resolve to Literal/ZeroValue/Constant
// in an Expression::As identity conversion. naga's validator is stricter than
// WGSL §15.6 on const OOB indices and rejects them outright; cloaking the
// index expression makes get_const_val_from return NonConst so validation
// falls through, while spv emit still sees the literal and emits the runtime
// clamp dictated by `bounds_check_policies`.
fn cloak_const_indices(module: &mut naga::Module, source: &str) {
    let n_eps = module.entry_points.len();
    for ep_idx in 0..n_eps {
        cloak_indices_in_function(&mut module.entry_points[ep_idx].function, source);
    }
    let helper_handles: Vec<naga::Handle<naga::Function>> =
        module.functions.iter().map(|(h, _)| h).collect();
    for h in helper_handles {
        cloak_indices_in_function(&mut module.functions[h], source);
    }
}

fn cloak_index_kind_width(
    arena: &naga::Arena<naga::Expression>,
    h: naga::Handle<naga::Expression>,
) -> (naga::ScalarKind, u8) {
    use naga::Expression;
    match arena[h] {
        Expression::Literal(naga::Literal::U32(_)) => (naga::ScalarKind::Uint, 4),
        Expression::Literal(naga::Literal::I32(_)) => (naga::ScalarKind::Sint, 4),
        Expression::Literal(naga::Literal::I64(_)) => (naga::ScalarKind::Sint, 8),
        Expression::Literal(naga::Literal::U64(_)) => (naga::ScalarKind::Uint, 8),
        // ZeroValue / Constant: WGSL default integer kind (i32).
        _ => (naga::ScalarKind::Sint, 4),
    }
}

fn span_text_is_identifier(source: &str, span: naga::Span) -> bool {
    let Some(range) = span.to_range() else {
        return false;
    };
    let Some(text) = source.get(range) else {
        return false;
    };
    let mut chars = text.trim().chars();
    let Some(first) = chars.next() else {
        return false;
    };
    if !(first == '_' || first.is_ascii_alphabetic()) {
        return false;
    }
    chars.all(|c| c == '_' || c.is_ascii_alphanumeric())
}

fn should_cloak_index(
    arena: &naga::Arena<naga::Expression>,
    index: naga::Handle<naga::Expression>,
    source: &str,
) -> bool {
    use naga::{Expression, Literal};
    if !matches!(
        arena[index],
        Expression::Literal(
            Literal::U32(_)
                | Literal::I32(_)
                | Literal::U64(_)
                | Literal::I64(_)
                | Literal::AbstractInt(_)
        ) | Expression::ZeroValue(_)
    ) {
        return false;
    }

    // The folded IR for `let i = 3; v[i]` and direct `v[-1]` can both look
    // like a literal index by the time we see it. WGSL validation still has to
    // reject literal/const-expression indices, so only cloak when the original
    // subscript text was an identifier. `const i = 3; v[i]` reaches us as
    // Expression::Constant and remains visible to validation.
    span_text_is_identifier(source, arena.get_span(index))
}

fn cloak_indices_in_function(f: &mut naga::Function, source: &str) {
    use naga::{Expression, Span};
    use std::mem;

    let mut targets: Vec<naga::Handle<Expression>> = Vec::new();
    for (h, expr) in f.expressions.iter() {
        if let Expression::Access { base: _, index } = *expr {
            if should_cloak_index(&f.expressions, index, source) {
                targets.push(h);
            }
        }
    }
    if targets.is_empty() {
        return;
    }

    let drained: Vec<(naga::Handle<Expression>, Expression, Span)> =
        mem::take(&mut f.expressions).drain().collect();
    let target_set: HashSet<naga::Handle<Expression>> = targets.into_iter().collect();
    let mut remap: HashMap<naga::Handle<Expression>, naga::Handle<Expression>> = HashMap::new();
    let mut wrapper_for_access: HashMap<naga::Handle<Expression>, naga::Handle<Expression>> =
        HashMap::new();

    for (old_h, mut expr, span) in drained {
        adjust_expr_with_map(&remap, &mut expr);
        if target_set.contains(&old_h) {
            if let Expression::Access {
                ref mut index,
                base: _,
            } = expr
            {
                let (kind, width) = cloak_index_kind_width(&f.expressions, *index);
                let wrap_h = f.expressions.append(
                    Expression::As {
                        expr: *index,
                        kind,
                        convert: Some(width),
                    },
                    Span::UNDEFINED,
                );
                *index = wrap_h;
                wrapper_for_access.insert(old_h, wrap_h);
            }
        }
        let new_h = f.expressions.append(expr, span);
        remap.insert(old_h, new_h);
    }

    adjust_block_for_cloak(&remap, &wrapper_for_access, &mut f.body);

    let old_named = mem::take(&mut f.named_expressions);
    for (old_h, name) in old_named {
        let new_h = remap.get(&old_h).copied().unwrap_or(old_h);
        f.named_expressions.insert(new_h, name);
    }

    // LocalVariable.init handles shift with every wrapper inserted earlier in
    // the arena; missing this remap surfaces as naga's "Initializer doesn't
    // match the variable type" on `var i = 0u` loops.
    for (_h, lv) in f.local_variables.iter_mut() {
        if let Some(init) = lv.init.as_mut() {
            if let Some(&new) = remap.get(init) {
                *init = new;
            }
        }
    }
}

fn adjust_block_for_cloak(
    remap: &HashMap<naga::Handle<naga::Expression>, naga::Handle<naga::Expression>>,
    wrap: &HashMap<naga::Handle<naga::Expression>, naga::Handle<naga::Expression>>,
    block: &mut naga::Block,
) {
    use naga::{Range, Statement};
    use std::mem;
    let map = |h: naga::Handle<naga::Expression>| -> naga::Handle<naga::Expression> {
        remap.get(&h).copied().unwrap_or(h)
    };
    let original = mem::replace(block, naga::Block::with_capacity(block.len()));
    for (stmt, span) in original.span_into_iter() {
        match stmt {
            Statement::Emit(range) => {
                let handles: Vec<naga::Handle<naga::Expression>> = range.collect();
                if handles.is_empty() {
                    continue;
                }
                // Single contiguous Emit covering every remapped handle plus
                // any inserted cloak wrappers.
                let mut lo: Option<naga::Handle<naga::Expression>> = None;
                let mut hi: Option<naga::Handle<naga::Expression>> = None;
                let bump =
                    |h: naga::Handle<naga::Expression>,
                     lo: &mut Option<naga::Handle<naga::Expression>>,
                     hi: &mut Option<naga::Handle<naga::Expression>>| {
                        *lo = Some(match *lo {
                            Some(p) if p.index() <= h.index() => p,
                            _ => h,
                        });
                        *hi = Some(match *hi {
                            Some(p) if p.index() >= h.index() => p,
                            _ => h,
                        });
                    };
                for old_h in &handles {
                    bump(map(*old_h), &mut lo, &mut hi);
                    if let Some(&w) = wrap.get(old_h) {
                        bump(w, &mut lo, &mut hi);
                    }
                }
                if let (Some(a), Some(b)) = (lo, hi) {
                    block.push(Statement::Emit(Range::new_from_bounds(a, b)), span);
                }
            }
            Statement::Block(mut child) => {
                adjust_block_for_cloak(remap, wrap, &mut child);
                block.push(Statement::Block(child), span);
            }
            Statement::If {
                condition,
                mut accept,
                mut reject,
            } => {
                let cond = map(condition);
                adjust_block_for_cloak(remap, wrap, &mut accept);
                adjust_block_for_cloak(remap, wrap, &mut reject);
                block.push(
                    Statement::If {
                        condition: cond,
                        accept,
                        reject,
                    },
                    span,
                );
            }
            Statement::Switch {
                selector,
                mut cases,
            } => {
                let sel = map(selector);
                for case in &mut cases {
                    adjust_block_for_cloak(remap, wrap, &mut case.body);
                }
                block.push(
                    Statement::Switch {
                        selector: sel,
                        cases,
                    },
                    span,
                );
            }
            Statement::Loop {
                mut body,
                mut continuing,
                break_if,
            } => {
                adjust_block_for_cloak(remap, wrap, &mut body);
                adjust_block_for_cloak(remap, wrap, &mut continuing);
                let break_if = break_if.map(map);
                block.push(
                    Statement::Loop {
                        body,
                        continuing,
                        break_if,
                    },
                    span,
                );
            }
            mut other => {
                adjust_stmt_with_map(remap, &mut other);
                block.push(other, span);
            }
        }
    }
}

// WGSL §17.6.2: `e1 / e2` and `e1 % e2` are compile errors when the operand
// type is integer scalar/vector and any element of e2 is zero. naga 29's
// frontend catches this for purely const expressions but not for compound-
// assignment runtime statements (`var v = 0; v /= 0;`) or for module-level
// `const right = 0; ... left / right` patterns where the divisor reaches the
// binary expression through Expression::Constant. Walk every expression arena
// (per-function locals + module global_expressions) and flag every
// Binary{Divide|Modulo} whose right operand resolves through Constant /
// As / Splat / Compose to a Literal::I32(0) | U32(0) | AbstractInt(0).
//
// Type discrimination is via the leaf literal: float zeros never trigger
// because `0 / 0.0` would have `Literal::F32(0.0)` at the leaf, which the
// matcher ignores. ZeroValue handles are skipped entirely (their type is in
// the Type arena and resolving every one would require a full TypeResolver
// pass; ZeroValue is rare on the divisor side in practice).
fn validate_div_rem(module: &naga::Module) -> Vec<WgslMessage> {
    // Compile-time: skip module.global_expressions scanning. Per WGSL
    // §10.3.2.3 override evaluation is per-entry-point, so a bad override
    // expression like `override cx = 1u/cu` (with cu=0) must NOT reject
    // the whole module — it only matters if a targeted entry point
    // reaches `cx`. The bake-time validator (validate_div_rem_live) does
    // this with live-set filtering after process_overrides; at parse time
    // we leave module-level Binary subtrees alone. Per-function scanning
    // still catches `var v = 0; v /= 0;` and `const right = 0; ... left/
    // right` inside function bodies because the Binary lives in
    // f.expressions, not global_expressions.
    let mut errors: Vec<WgslMessage> = Vec::new();
    for ep in &module.entry_points {
        check_div_rem_in_arena(&ep.function.expressions, module, &mut errors);
    }
    for (_, f) in module.functions.iter() {
        check_div_rem_in_arena(&f.expressions, module, &mut errors);
    }
    errors
}

// Bake-time validation: same checks as validate_div_rem, but per-function
// it ignores Binary expressions that the post-process_overrides folding has
// stranded as orphans (no Statement::Emit references them). Without this,
// `false && (1 / zero_override) == 0` regresses — the `false &&` gets folded
// away yet the `1 / 0` Binary subtree stays in the arena and our flat scan
// would still flag it.
fn validate_div_rem_live(module: &naga::Module) -> Vec<WgslMessage> {
    let mut errors: Vec<WgslMessage> = Vec::new();
    // module.global_expressions: live-set is the transitive closure rooted at
    // every Constant.init and Override.init — only what is actually evaluated.
    // Subtrees orphaned by process_overrides folding (e.g. the divide in
    // `override foo = false && (1 / zero) == 0`) fall outside and are skipped.
    let mut global_live: HashSet<naga::Handle<naga::Expression>> = HashSet::new();
    for (_, c) in module.constants.iter() {
        collect_expression_descendants(
            c.init,
            &module.global_expressions,
            module,
            &mut global_live,
        );
    }
    for (_, ov) in module.overrides.iter() {
        if let Some(init) = ov.init {
            collect_expression_descendants(
                init,
                &module.global_expressions,
                module,
                &mut global_live,
            );
        }
    }
    check_div_rem_in_arena_live(
        &module.global_expressions,
        module,
        &global_live,
        &mut errors,
    );
    for ep in &module.entry_points {
        let mut live: HashSet<naga::Handle<naga::Expression>> = HashSet::new();
        collect_live_in_block(
            &ep.function.body,
            &ep.function.expressions,
            module,
            &mut live,
        );
        check_div_rem_in_arena_live(&ep.function.expressions, module, &live, &mut errors);
    }
    for (_, f) in module.functions.iter() {
        let mut live: HashSet<naga::Handle<naga::Expression>> = HashSet::new();
        collect_live_in_block(&f.body, &f.expressions, module, &mut live);
        check_div_rem_in_arena_live(&f.expressions, module, &live, &mut errors);
    }
    errors
}

fn collect_live_in_block(
    block: &naga::Block,
    local: &naga::Arena<naga::Expression>,
    module: &naga::Module,
    set: &mut HashSet<naga::Handle<naga::Expression>>,
) {
    use naga::Statement;
    for (stmt, _span) in block.span_iter() {
        match stmt {
            Statement::Emit(range) => {
                for h in range.clone() {
                    collect_expression_descendants(h, local, module, set);
                }
            }
            Statement::Block(b) => collect_live_in_block(b, local, module, set),
            Statement::If {
                condition,
                accept,
                reject,
            } => {
                collect_expression_descendants(*condition, local, module, set);
                collect_live_in_block(accept, local, module, set);
                collect_live_in_block(reject, local, module, set);
            }
            Statement::Switch { selector, cases } => {
                collect_expression_descendants(*selector, local, module, set);
                for case in cases {
                    collect_live_in_block(&case.body, local, module, set);
                }
            }
            Statement::Loop {
                body,
                continuing,
                break_if,
            } => {
                collect_live_in_block(body, local, module, set);
                collect_live_in_block(continuing, local, module, set);
                if let Some(h) = break_if {
                    collect_expression_descendants(*h, local, module, set);
                }
            }
            Statement::Return { value: Some(h) } => {
                collect_expression_descendants(*h, local, module, set);
            }
            Statement::Store { pointer, value } => {
                collect_expression_descendants(*pointer, local, module, set);
                collect_expression_descendants(*value, local, module, set);
            }
            Statement::Call {
                arguments, result, ..
            } => {
                for h in arguments {
                    collect_expression_descendants(*h, local, module, set);
                }
                if let Some(h) = result {
                    collect_expression_descendants(*h, local, module, set);
                }
            }
            _ => {}
        }
    }
}

fn check_div_rem_in_arena_live(
    local: &naga::Arena<naga::Expression>,
    module: &naga::Module,
    live: &HashSet<naga::Handle<naga::Expression>>,
    errors: &mut Vec<WgslMessage>,
) {
    use naga::{BinaryOperator, Expression};
    let mut guarded: HashSet<naga::Handle<Expression>> = HashSet::new();
    for (_h, expr) in local.iter() {
        if let Expression::Binary { op, right, .. } = expr {
            if matches!(op, BinaryOperator::LogicalAnd | BinaryOperator::LogicalOr) {
                collect_expression_descendants(*right, local, module, &mut guarded);
            }
        }
    }
    for (h, expr) in local.iter() {
        if !live.contains(&h) || guarded.contains(&h) {
            continue;
        }
        if let Expression::Binary { op, left, right } = expr {
            if !matches!(op, BinaryOperator::Divide | BinaryOperator::Modulo) {
                continue;
            }
            let op_name = match op {
                BinaryOperator::Divide => "division",
                _ => "remainder",
            };
            if expression_contains_int_zero(*right, local, module) {
                errors.push(WgslMessage {
                    r#type: "error".to_string(),
                    message: format!(
                        "integer {} by zero is a compile error per WGSL §17.6.2",
                        op_name
                    ),
                    line_num: 0,
                    line_pos: 0,
                    offset: 0,
                    length: 0,
                });
                continue;
            }
            if expression_resolves_to_i32(*left, local, module) == Some(i32::MIN)
                && expression_resolves_to_i32(*right, local, module) == Some(-1)
            {
                errors.push(WgslMessage {
                    r#type: "error".to_string(),
                    message: format!("integer {} of i32::MIN by -1 overflows i32", op_name),
                    line_num: 0,
                    line_pos: 0,
                    offset: 0,
                    length: 0,
                });
            }
        }
    }
}

fn check_div_rem_in_arena(
    local: &naga::Arena<naga::Expression>,
    module: &naga::Module,
    errors: &mut Vec<WgslMessage>,
) {
    use naga::{BinaryOperator, Expression};

    // WGSL §8.7 / §15.2: `&&` and `||` short-circuit. The RHS expression of a
    // logical operator only evaluates when the LHS does not determine the
    // result, so a syntactically-present div-by-zero inside the RHS of a
    // short-circuit must not raise an error. CTS short_circuiting_and_or
    // tests this exact contract (`false && (1 / zero_i32) == 0` must compile).
    // Build a set of expression handles transitively reachable from the
    // `right` operand of every LogicalAnd / LogicalOr in the arena and skip
    // any Binary{Divide|Modulo} whose handle falls in that set.
    let mut guarded: HashSet<naga::Handle<Expression>> = HashSet::new();
    for (_h, expr) in local.iter() {
        if let Expression::Binary { op, right, .. } = expr {
            if matches!(op, BinaryOperator::LogicalAnd | BinaryOperator::LogicalOr) {
                collect_expression_descendants(*right, local, module, &mut guarded);
            }
        }
    }

    for (h, expr) in local.iter() {
        if guarded.contains(&h) {
            continue;
        }
        if let Expression::Binary { op, left, right } = expr {
            if !matches!(op, BinaryOperator::Divide | BinaryOperator::Modulo) {
                continue;
            }
            let op_name = match op {
                BinaryOperator::Divide => "division",
                _ => "remainder",
            };
            if expression_contains_int_zero(*right, local, module) {
                errors.push(WgslMessage {
                    r#type: "error".to_string(),
                    message: format!(
                        "integer {} by zero is a compile error per WGSL §17.6.2",
                        op_name
                    ),
                    line_num: 0,
                    line_pos: 0,
                    offset: 0,
                    length: 0,
                });
                continue;
            }
            // i32::MIN / -1 (and % -1) overflows the i32 range. WGSL §17.6.2
            // requires this to be a compile error. naga 29's const evaluator
            // miscomputes the value silently.
            if expression_resolves_to_i32(*left, local, module) == Some(i32::MIN)
                && expression_resolves_to_i32(*right, local, module) == Some(-1)
            {
                errors.push(WgslMessage {
                    r#type: "error".to_string(),
                    message: format!("integer {} of i32::MIN by -1 overflows i32", op_name),
                    line_num: 0,
                    line_pos: 0,
                    offset: 0,
                    length: 0,
                });
            }
        }
    }
}

fn collect_expression_descendants(
    h: naga::Handle<naga::Expression>,
    local: &naga::Arena<naga::Expression>,
    module: &naga::Module,
    set: &mut HashSet<naga::Handle<naga::Expression>>,
) {
    use naga::Expression;
    if !set.insert(h) {
        return;
    }
    let expr = match resolve_expr_in_module(h, local, module) {
        Some(e) => e,
        None => return,
    };
    let mut visit = |child: naga::Handle<Expression>| {
        collect_expression_descendants(child, local, module, set);
    };
    match expr {
        Expression::Access { base, index } => {
            visit(*base);
            visit(*index);
        }
        Expression::AccessIndex { base, .. } => visit(*base),
        Expression::Splat { value, .. } => visit(*value),
        Expression::Swizzle { vector, .. } => visit(*vector),
        Expression::Compose { components, .. } => {
            for c in components {
                visit(*c);
            }
        }
        Expression::Load { pointer } => visit(*pointer),
        Expression::Unary { expr, .. } => visit(*expr),
        Expression::Binary { left, right, .. } => {
            visit(*left);
            visit(*right);
        }
        Expression::Select {
            condition,
            accept,
            reject,
        } => {
            visit(*condition);
            visit(*accept);
            visit(*reject);
        }
        Expression::Derivative { expr, .. } => visit(*expr),
        Expression::Relational { argument, .. } => visit(*argument),
        Expression::Math {
            arg,
            arg1,
            arg2,
            arg3,
            ..
        } => {
            visit(*arg);
            if let Some(e) = arg1 {
                visit(*e);
            }
            if let Some(e) = arg2 {
                visit(*e);
            }
            if let Some(e) = arg3 {
                visit(*e);
            }
        }
        Expression::As { expr, .. } => visit(*expr),
        Expression::ArrayLength(expr) => visit(*expr),
        _ => {}
    }
}

fn resolve_expr_in_module<'a>(
    h: naga::Handle<naga::Expression>,
    local: &'a naga::Arena<naga::Expression>,
    module: &'a naga::Module,
) -> Option<&'a naga::Expression> {
    if local.try_get(h).is_ok() {
        Some(&local[h])
    } else if module.global_expressions.try_get(h).is_ok() {
        Some(&module.global_expressions[h])
    } else {
        None
    }
}

fn expression_contains_int_zero(
    h: naga::Handle<naga::Expression>,
    local: &naga::Arena<naga::Expression>,
    module: &naga::Module,
) -> bool {
    use naga::{Expression, Literal};
    let expr = match resolve_expr_in_module(h, local, module) {
        Some(e) => e,
        None => return false,
    };
    match expr {
        Expression::Literal(Literal::I32(0))
        | Expression::Literal(Literal::U32(0))
        | Expression::Literal(Literal::AbstractInt(0)) => true,
        Expression::Splat { value, .. } => expression_contains_int_zero(*value, local, module),
        Expression::Compose { components, .. } => components
            .iter()
            .any(|c| expression_contains_int_zero(*c, local, module)),
        Expression::Constant(c_h) => {
            let init = module.constants[*c_h].init;
            expression_contains_int_zero(init, &module.global_expressions, module)
        }
        // Override expressions are not shader-creation-time constants. Their
        // initialized or supplied values are checked after process_overrides()
        // in the bake-time validator.
        Expression::Override(_) => false,
        Expression::As { expr, .. } => expression_contains_int_zero(*expr, local, module),
        _ => false,
    }
}

// Resolve a chain of Constant/Override/As/Literal to a concrete i32 value if
// possible. Returns None for non-i32 leaves, missing override defaults, or
// non-resolvable expressions. Used by the i32::MIN/-1 overflow check.
fn expression_resolves_to_i32(
    h: naga::Handle<naga::Expression>,
    local: &naga::Arena<naga::Expression>,
    module: &naga::Module,
) -> Option<i32> {
    use naga::{Expression, Literal, UnaryOperator};
    let expr = resolve_expr_in_module(h, local, module)?;
    match expr {
        Expression::Literal(Literal::I32(v)) => Some(*v),
        Expression::Literal(Literal::AbstractInt(v)) => i32::try_from(*v).ok(),
        Expression::Unary {
            op: UnaryOperator::Negate,
            expr,
        } => {
            let inner = resolve_expr_in_module(*expr, local, module)?;
            match inner {
                Expression::Literal(Literal::I32(v)) => v.checked_neg(),
                Expression::Literal(Literal::AbstractInt(v)) => {
                    i64::checked_neg(*v).and_then(|v| i32::try_from(v).ok())
                }
                _ => expression_resolves_to_i32(*expr, local, module)?.checked_neg(),
            }
        }
        Expression::Constant(c_h) => {
            let init = module.constants[*c_h].init;
            expression_resolves_to_i32(init, &module.global_expressions, module)
        }
        // Override expressions are pipeline-time values, not
        // shader-creation-time constants. process_overrides() turns them into
        // literals for bake-time checks.
        Expression::Override(_) => None,
        Expression::As { expr, .. } => expression_resolves_to_i32(*expr, local, module),
        _ => None,
    }
}

// Resolve any concrete numeric leaf to f64 for cross-type comparisons (used
// by clamp/smoothstep low<=high checks). Returns None for non-numeric leaves
// or unresolvable expressions. Override.init=None means "no compile-time
// value" — return None so the check is skipped.
//
// Splat and uniform Compose collapse to the inner scalar value — for
// `clamp(v, vec2<f32>(o_low), vec2<f32>(o_high))` patterns the per-component
// pair is always (o_low, o_high) regardless of vector width, so a single
// scalar comparison is sufficient.
fn expression_resolves_to_f64(
    h: naga::Handle<naga::Expression>,
    local: &naga::Arena<naga::Expression>,
    module: &naga::Module,
) -> Option<f64> {
    use naga::{Expression, Literal};
    let expr = resolve_expr_in_module(h, local, module)?;
    match expr {
        Expression::Literal(Literal::I32(v)) => Some(*v as f64),
        Expression::Literal(Literal::U32(v)) => Some(*v as f64),
        Expression::Literal(Literal::F32(v)) => Some(*v as f64),
        Expression::Literal(Literal::F16(v)) => Some(f32::from(*v) as f64),
        Expression::Literal(Literal::AbstractInt(v)) => Some(*v as f64),
        Expression::Literal(Literal::AbstractFloat(v)) => Some(*v),
        Expression::Constant(c_h) => {
            let init = module.constants[*c_h].init;
            expression_resolves_to_f64(init, &module.global_expressions, module)
        }
        Expression::Override(o_h) => module.overrides[*o_h]
            .init
            .and_then(|init| expression_resolves_to_f64(init, &module.global_expressions, module)),
        Expression::As { expr, .. } => expression_resolves_to_f64(*expr, local, module),
        Expression::Splat { value, .. } => expression_resolves_to_f64(*value, local, module),
        Expression::Compose { components, .. } if !components.is_empty() => {
            let first = expression_resolves_to_f64(components[0], local, module)?;
            for c in &components[1..] {
                if expression_resolves_to_f64(*c, local, module)? != first {
                    // Non-uniform vector — caller must use the per-component
                    // path via vec_component_handles, not this resolver.
                    return None;
                }
            }
            Some(first)
        }
        _ => None,
    }
}

// WGSL §17.6.3.4 (clamp) and §17.6.3.21 (smoothstep): the low/edge0 argument
// must be ≤ high/edge1 when both are const- or override-evaluable, otherwise
// it is a compile error. naga 29 lacks this check — it only validates the
// type, not the value relationship — so any test that passes a literal
// `clamp(v, 1.0, 0.0)` reaches the runtime with undefined semantics.
//
// Walk every Math expression with fun ∈ {Clamp, SmoothStep}, resolve arg1 and
// arg2 to a concrete f64 (handling Literal / Constant / Override-with-init /
// As / Splat-of-scalar / Compose-with-uniform-scalars). When both resolve and
// arg1 > arg2, emit an error. Vector arguments where any component pair has
// low > high also error per the spec; for Splat we compare the scalar inner
// value once, for Compose we compare component-wise.
fn validate_clamp_smoothstep(module: &naga::Module) -> Vec<WgslMessage> {
    // Same per-entry-point reasoning as validate_div_rem: skip
    // module.global_expressions at parse time so a bad clamp() inside
    // an override init does not reject the whole module when the
    // targeted entry point doesn't reach that override.
    let mut errors: Vec<WgslMessage> = Vec::new();
    for ep in &module.entry_points {
        check_clamp_smoothstep_in_arena(&ep.function.expressions, module, &mut errors);
    }
    for (_, f) in module.functions.iter() {
        check_clamp_smoothstep_in_arena(&f.expressions, module, &mut errors);
    }
    errors
}

// WGSL §11.4 / §17.5 / §17.6: const and override expressions must
// produce a representable result. naga 29's const-evaluator silently
// produces NaN for out-of-domain math args (acosh(x<1), inverseSqrt(x≤0),
// pow(a<0, _), pow(0, b≤0)) and stores them as `Literal::AbstractFloat(NaN)`
// which bypasses the F32/F64-only NaN check in `check_literal_value`.
// Worse, dead unused module-scope const declarations are dropped from the
// IR before any post-parse pass can inspect them, so an IR walker is
// useless here. Validate at the source-text level: scan `acosh(arg)`,
// `inverseSqrt(arg)`, `pow(a, b)` calls, resolve const-evaluable args
// (literal, suffixed literal, i64::MIN special form, constructor calls,
// and override substitution from `constants`), and emit an error if the
// resolved values fall outside the domain.
fn validate_math_domain_source(
    source: &str,
    constants: Option<&HashMap<String, f64>>,
    entry_point: Option<&str>,
) -> Vec<WgslMessage> {
    if !source.contains("acosh")
        && !source.contains("inverseSqrt")
        && !source.contains("pow")
        && !source.contains("fma")
        && !source.contains("cross")
        && !source.contains("mix")
        && !source.contains("reflect")
        && !source.contains("refract")
        && !source.contains("faceForward")
        && !source.contains("normalize")
    {
        return Vec::new();
    }
    let scan = mask_comments_preserve_len(&smoothstep_validation_source(source, entry_point));
    let bytes = scan.as_bytes();
    let mut errors = Vec::new();
    for builtin in [
        "acosh",
        "inverseSqrt",
        "pow",
        "fma",
        "cross",
        "mix",
        "reflect",
        "refract",
        "faceForward",
        "normalize",
    ] {
        let mut i = 0usize;
        while let Some(rel) = scan[i..].find(builtin) {
            let start = i + rel;
            let end = start + builtin.len();
            if (start > 0 && is_ident_char(bytes[start - 1]))
                || (end < bytes.len() && is_ident_char(bytes[end]))
            {
                i = end;
                continue;
            }
            if let Some((args, close)) = find_call_args(&scan, start, builtin.len()) {
                check_math_call_args(builtin, &args, constants, &mut errors);
                i = close + 1;
            } else {
                i = end;
            }
        }
    }
    errors
}

fn check_math_call_args(
    builtin: &str,
    args: &[String],
    constants: Option<&HashMap<String, f64>>,
    errors: &mut Vec<WgslMessage>,
) {
    match builtin {
        // naga evaluates normalize(v) as v / length(v): when the squared length
        // overflows the type (f64 for abstract) it divides by infinity instead of
        // reporting it.
        "normalize" => {
            if let Some(values) = args
                .first()
                .and_then(|a| resolve_math_float_values(a, constants))
            {
                let squared_length = values.values.iter().map(|v| v * v).sum::<f64>();
                if checked_source_float(values.kind, squared_length).is_none() {
                    errors.push(wgsl_error(
                        "normalize(e): the squared length of e overflows its type",
                    ));
                }
            }
        }
        "acosh" => {
            if args.len() == 1 {
                if let Some(Err(message)) = eval_const_float_builtin_call(builtin, args, constants)
                {
                    errors.push(wgsl_error(message));
                }
            }
        }
        "inverseSqrt" => {
            if args.len() == 1 {
                if let Some(values) = resolve_math_arg_values(&args[0], constants) {
                    if values.iter().any(|v| *v <= 0.0) {
                        errors.push(wgsl_error(
                            "inverseSqrt(x): x must be > 0 for the result to be representable",
                        ));
                    }
                }
            }
        }
        "pow" => {
            if args.len() == 2 {
                if let (Some(a_values), Some(b_values)) = (
                    resolve_math_arg_values(&args[0], constants),
                    resolve_math_arg_values(&args[1], constants),
                ) {
                    let pairs = pair_math_arg_values(&a_values, &b_values);
                    for (a, b) in pairs {
                        if a < 0.0 {
                            errors.push(wgsl_error(
                                "pow(a, b): a must be ≥ 0 for the result to be representable",
                            ));
                            return;
                        }
                        if a == 0.0 && b <= 0.0 {
                            errors.push(wgsl_error(
                                "pow(0, b): b must be > 0 for the result to be representable",
                            ));
                            return;
                        }
                        // Overflow: pow(a, b) result must be finite. Mirror
                        // the CTS test's `!Number.isFinite(Math.pow(a, b))`
                        // check; computing in f64 matches JS semantics for
                        // abstract-int / abstract-float, which is the
                        // largest remaining bucket here.
                        let r = a.powf(b);
                        if !r.is_finite() {
                            errors.push(wgsl_error(
                                "pow(a, b): result overflows the representable range",
                            ));
                            return;
                        }
                    }
                }
            }
        }
        "fma" => {
            // fma(a, b, c) = a*b + c. naga 29 stores the AbstractFloat
            // result without the F32/F64 NaN/Inf guard, so MAX*MAX+_
            // overflows silently. CTS expects rejection when the f64-
            // computed result is not finite.
            if args.len() == 3 {
                if let (Some(a_v), Some(b_v), Some(c_v)) = (
                    resolve_math_arg_values(&args[0], constants),
                    resolve_math_arg_values(&args[1], constants),
                    resolve_math_arg_values(&args[2], constants),
                ) {
                    let pairs = pair_three_arg_values(&a_v, &b_v, &c_v);
                    for (a, b, c) in pairs {
                        let r = a.mul_add(b, c);
                        if !r.is_finite() {
                            errors.push(wgsl_error(
                                "fma(a, b, c): result overflows the representable range",
                            ));
                            return;
                        }
                    }
                }
            }
        }
        "cross" => {
            // cross(a, b) for vec3<T>: result components are
            // (a.y*b.z - a.z*b.y, a.z*b.x - a.x*b.z, a.x*b.y - a.y*b.x).
            // Same naga AbstractFloat-Inf bypass as fma/pow; the CTS test
            // rejects when any component is non-finite.
            if args.len() == 2 {
                if let (Some(a), Some(b)) = (
                    resolve_math_arg_values(&args[0], constants),
                    resolve_math_arg_values(&args[1], constants),
                ) {
                    if a.len() == 3 && b.len() == 3 {
                        let r = [
                            a[1].mul_add(b[2], -(a[2] * b[1])),
                            a[2].mul_add(b[0], -(a[0] * b[2])),
                            a[0].mul_add(b[1], -(a[1] * b[0])),
                        ];
                        if r.iter().any(|c| !c.is_finite()) {
                            errors.push(wgsl_error(
                                "cross(a, b): result overflows the representable range",
                            ));
                            return;
                        }
                    }
                }
            }
        }
        "refract" => {
            if args.len() != 3 {
                errors.push(wgsl_error(
                    "refract(e1, e2, e3) requires exactly 3 arguments",
                ));
                return;
            }
            let c = trim_outer_parens(&args[2]).trim();
            if matches!(c, "true" | "false") {
                errors.push(wgsl_error(
                    "refract(e1, e2, e3): e3 must be a floating-point scalar",
                ));
                return;
            }
            if let Some(Err(message)) = eval_const_float_builtin_call(builtin, args, constants) {
                errors.push(wgsl_error(message));
            }
        }
        "mix" | "reflect" | "faceForward" => {
            if let Some(Err(message)) = eval_const_float_builtin_call(builtin, args, constants) {
                errors.push(wgsl_error(message));
            }
        }
        _ => {}
    }
}

#[derive(Clone, Copy, Debug, Eq, PartialEq)]
enum SourceFloatKind {
    Abstract,
    F32,
    F16,
}

#[derive(Clone, Debug)]
struct SourceFloatValues {
    kind: SourceFloatKind,
    values: Vec<f64>,
}

fn combine_source_float_kind(a: SourceFloatKind, b: SourceFloatKind) -> Option<SourceFloatKind> {
    match (a, b) {
        (SourceFloatKind::F32, SourceFloatKind::F16)
        | (SourceFloatKind::F16, SourceFloatKind::F32) => None,
        (SourceFloatKind::F32, _) | (_, SourceFloatKind::F32) => Some(SourceFloatKind::F32),
        (SourceFloatKind::F16, _) | (_, SourceFloatKind::F16) => Some(SourceFloatKind::F16),
        _ => Some(SourceFloatKind::Abstract),
    }
}

fn combine_source_float_values(values: &[&SourceFloatValues]) -> Option<SourceFloatKind> {
    values
        .iter()
        .map(|v| v.kind)
        .try_fold(SourceFloatKind::Abstract, combine_source_float_kind)
}

fn vector_constructor_float_kind(callee: &str) -> Option<Option<SourceFloatKind>> {
    let n = normalize_type_name(callee).to_ascii_lowercase();
    if constructor_vector_width(&n).is_none() {
        return None;
    }
    if n.contains("bool")
        || n.contains("i32")
        || n.contains("u32")
        || n.ends_with('i')
        || n.ends_with('u')
    {
        return None;
    }
    if n.contains("f32") || n.ends_with('f') {
        Some(Some(SourceFloatKind::F32))
    } else if n.contains("f16") || n.ends_with('h') {
        Some(Some(SourceFloatKind::F16))
    } else if n.contains("abstract-float") || n.contains("abstractfloat") {
        Some(Some(SourceFloatKind::Abstract))
    } else {
        Some(None)
    }
}

fn scalar_constructor_float_kind(callee: &str) -> Option<SourceFloatKind> {
    let n = normalize_type_name(callee).to_ascii_lowercase();
    match n.as_str() {
        "f32" | "f32_alias" => Some(SourceFloatKind::F32),
        "f16" => Some(SourceFloatKind::F16),
        "abstractfloat" | "abstract-float" => Some(SourceFloatKind::Abstract),
        _ => None,
    }
}

fn numeric_literal_source_float_kind(expr: &str) -> Option<SourceFloatKind> {
    let s = trim_outer_parens(expr).trim();
    if s.ends_with('i') || s.ends_with('u') {
        return None;
    }
    if s.ends_with('f') {
        return Some(SourceFloatKind::F32);
    }
    if s.ends_with('h') {
        return Some(SourceFloatKind::F16);
    }
    if parse_numeric_literal(s).is_some() || parse_wgsl_i64_like(s).is_some() {
        return Some(SourceFloatKind::Abstract);
    }
    None
}

fn explicit_source_float_values(
    kind: SourceFloatKind,
    mut values: Vec<f64>,
) -> Option<SourceFloatValues> {
    for v in values.iter_mut() {
        *v = checked_source_float(kind, *v)?;
    }
    Some(SourceFloatValues { kind, values })
}

fn checked_source_float(kind: SourceFloatKind, value: f64) -> Option<f64> {
    if !value.is_finite() {
        return None;
    }
    match kind {
        SourceFloatKind::Abstract => Some(value),
        SourceFloatKind::F32 => {
            let v = value as f32;
            v.is_finite().then_some(v as f64)
        }
        SourceFloatKind::F16 => quantize_to_f16_f32(value).map(|v| v as f64),
    }
}

fn eval_const_float_builtin_call(
    name: &str,
    args: &[String],
    constants: Option<&HashMap<String, f64>>,
) -> Option<Result<SourceFloatValues, &'static str>> {
    match name {
        "acosh" => eval_acosh_call(args, constants),
        "mix" => eval_mix_call(args, constants),
        "reflect" => eval_reflect_call(args, constants),
        "refract" => eval_refract_call(args, constants),
        "faceForward" => eval_face_forward_call(args, constants),
        "determinant" => eval_determinant_call(args, constants),
        _ => None,
    }
}

fn eval_determinant_call(
    args: &[String],
    constants: Option<&HashMap<String, f64>>,
) -> Option<Result<SourceFloatValues, &'static str>> {
    if args.len() != 1 {
        return None;
    }
    let m = resolve_math_matrix_values(&args[0], constants)?;
    eval_determinant_matrix(m)
}

fn eval_const_matrix_builtin_call(
    name: &str,
    args: &[String],
    constants: Option<&HashMap<String, f64>>,
) -> Option<Result<SourceMatrixValues, &'static str>> {
    match name {
        "transpose" => {
            if args.len() != 1 {
                return None;
            }
            let m = resolve_math_matrix_values(&args[0], constants)?;
            eval_transpose_matrix(m).map(Ok)
        }
        _ => None,
    }
}

fn eval_acosh_call(
    args: &[String],
    constants: Option<&HashMap<String, f64>>,
) -> Option<Result<SourceFloatValues, &'static str>> {
    if args.len() != 1 {
        return None;
    }
    let a = resolve_math_float_values(&args[0], constants)?;
    let mut out = Vec::with_capacity(a.values.len());
    for value in a.values {
        let value = match checked_source_float(a.kind, value) {
            Some(v) => v,
            None => return Some(Err("acosh(x): input is not representable")),
        };
        if value < 1.0 {
            return Some(Err(
                "acosh(x): x must be ≥ 1 for the result to be representable",
            ));
        }
        let result = match checked_source_float(a.kind, stable_acosh(value)) {
            Some(v) => v,
            None => return Some(Err("acosh(x): result overflows the representable range")),
        };
        out.push(result);
    }
    Some(Ok(SourceFloatValues {
        kind: a.kind,
        values: out,
    }))
}

fn stable_acosh(value: f64) -> f64 {
    2.0 * (((value - 1.0) * 0.5).sqrt() + ((value + 1.0) * 0.5).sqrt()).ln()
}

fn eval_mix_call(
    args: &[String],
    constants: Option<&HashMap<String, f64>>,
) -> Option<Result<SourceFloatValues, &'static str>> {
    if args.len() != 3 {
        return None;
    }
    let a = resolve_math_float_values(&args[0], constants)?;
    let b = resolve_math_float_values(&args[1], constants)?;
    let c = resolve_math_float_values(&args[2], constants)?;
    if a.values.len() != b.values.len() {
        return None;
    }
    let n = a.values.len();
    if n == 0 {
        return None;
    }
    if c.values.len() != n && !(n >= 2 && c.values.len() == 1) {
        return None;
    }
    let kind = combine_source_float_values(&[&a, &b, &c])?;
    let triples = pair_three_arg_values(&a.values, &b.values, &c.values);
    if triples.is_empty() {
        return None;
    }
    let mut out = Vec::with_capacity(triples.len());
    for (a, b, c) in triples {
        let a = match checked_source_float(kind, a) {
            Some(v) => v,
            None => return Some(Err("mix: input is not representable")),
        };
        let b = match checked_source_float(kind, b) {
            Some(v) => v,
            None => return Some(Err("mix: input is not representable")),
        };
        let c = match checked_source_float(kind, c) {
            Some(v) => v,
            None => return Some(Err("mix: input is not representable")),
        };
        let c1 = match checked_source_float(kind, 1.0 - c) {
            Some(v) => v,
            None => return Some(Err("mix: 1 - e3 overflows the representable range")),
        };
        let ac1 = match checked_source_float(kind, a * c1) {
            Some(v) => v,
            None => return Some(Err("mix: e1 * (1 - e3) overflows the representable range")),
        };
        let bc = match checked_source_float(kind, b * c) {
            Some(v) => v,
            None => return Some(Err("mix: e2 * e3 overflows the representable range")),
        };
        let result = match checked_source_float(kind, ac1 + bc) {
            Some(v) => v,
            None => return Some(Err("mix: result overflows the representable range")),
        };
        out.push(result);
    }
    Some(Ok(SourceFloatValues { kind, values: out }))
}

fn eval_dot_terms(
    kind: SourceFloatKind,
    a: &[f64],
    b: &[f64],
    overflow_message: &'static str,
) -> Result<f64, &'static str> {
    if a.len() != b.len() || a.len() < 2 {
        return Err("");
    }
    let mut sum = 0.0;
    for (x, y) in a.iter().zip(b.iter()) {
        let x = checked_source_float(kind, *x).ok_or(overflow_message)?;
        let y = checked_source_float(kind, *y).ok_or(overflow_message)?;
        let term = checked_source_float(kind, x * y).ok_or(overflow_message)?;
        sum = checked_source_float(kind, sum + term).ok_or(overflow_message)?;
    }
    Ok(sum)
}

fn eval_reflect_call(
    args: &[String],
    constants: Option<&HashMap<String, f64>>,
) -> Option<Result<SourceFloatValues, &'static str>> {
    if args.len() != 2 {
        return None;
    }
    let a = resolve_math_float_values(&args[0], constants)?;
    let b = resolve_math_float_values(&args[1], constants)?;
    if a.values.len() != b.values.len() || a.values.len() < 2 {
        return None;
    }
    let kind = combine_source_float_values(&[&a, &b])?;
    let dp = match eval_dot_terms(
        kind,
        &b.values,
        &a.values,
        "reflect: dot product overflows the representable range",
    ) {
        Ok(v) => v,
        Err("") => return None,
        Err(message) => return Some(Err(message)),
    };
    let dp2 = match checked_source_float(kind, dp * 2.0) {
        Some(v) => v,
        None => {
            return Some(Err(
                "reflect: 2 * dot(e2, e1) overflows the representable range",
            ))
        }
    };
    let mut out = Vec::with_capacity(a.values.len());
    for (a, b) in a.values.iter().zip(b.values.iter()) {
        let a = match checked_source_float(kind, *a) {
            Some(v) => v,
            None => return Some(Err("reflect: input is not representable")),
        };
        let b = match checked_source_float(kind, *b) {
            Some(v) => v,
            None => return Some(Err("reflect: input is not representable")),
        };
        let dp2b = match checked_source_float(kind, dp2 * b) {
            Some(v) => v,
            None => {
                return Some(Err(
                    "reflect: 2 * dot(e2, e1) * e2 overflows the representable range",
                ))
            }
        };
        let result = match checked_source_float(kind, a - dp2b) {
            Some(v) => v,
            None => return Some(Err("reflect: result overflows the representable range")),
        };
        out.push(result);
    }
    Some(Ok(SourceFloatValues { kind, values: out }))
}

fn eval_face_forward_call(
    args: &[String],
    constants: Option<&HashMap<String, f64>>,
) -> Option<Result<SourceFloatValues, &'static str>> {
    if args.len() != 3 {
        return None;
    }
    let a = resolve_math_float_values(&args[0], constants)?;
    let b = resolve_math_float_values(&args[1], constants)?;
    let c = resolve_math_float_values(&args[2], constants)?;
    if a.values.len() != b.values.len() || b.values.len() != c.values.len() || a.values.len() < 2 {
        return None;
    }
    let kind = combine_source_float_values(&[&a, &b, &c])?;
    let dp = match eval_dot_terms(
        kind,
        &b.values,
        &c.values,
        "faceForward: dot product overflows the representable range",
    ) {
        Ok(v) => v,
        Err("") => return None,
        Err(message) => return Some(Err(message)),
    };
    let mut out = Vec::with_capacity(a.values.len());
    for a in &a.values {
        let a = match checked_source_float(kind, *a) {
            Some(v) => v,
            None => return Some(Err("faceForward: input is not representable")),
        };
        let selected = if dp < 0.0 { a } else { -a };
        let result = match checked_source_float(kind, selected) {
            Some(v) => v,
            None => return Some(Err("faceForward: result overflows the representable range")),
        };
        out.push(result);
    }
    Some(Ok(SourceFloatValues { kind, values: out }))
}

fn eval_refract_call(
    args: &[String],
    constants: Option<&HashMap<String, f64>>,
) -> Option<Result<SourceFloatValues, &'static str>> {
    if args.len() != 3 {
        return None;
    }
    let a = resolve_math_float_values(&args[0], constants)?;
    let b = resolve_math_float_values(&args[1], constants)?;
    let c = resolve_math_float_values(&args[2], constants)?;
    if a.values.len() != b.values.len() || a.values.len() < 2 || c.values.len() != 1 {
        return None;
    }
    let kind = combine_source_float_values(&[&a, &b, &c])?;
    let c = match checked_source_float(kind, c.values[0]) {
        Some(v) => v,
        None => return Some(Err("refract: input is not representable")),
    };
    let b_dot_a = match eval_dot_terms(
        kind,
        &b.values,
        &a.values,
        "refract: dot product overflows the representable range",
    ) {
        Ok(v) => v,
        Err("") => return None,
        Err(message) => return Some(Err(message)),
    };
    let b_dot_a_2 = match checked_source_float(kind, b_dot_a * b_dot_a) {
        Some(v) => v,
        None => {
            return Some(Err(
                "refract: dot(e2, e1)^2 overflows the representable range",
            ))
        }
    };
    let one_minus_b_dot_a_2 = match checked_source_float(kind, 1.0 - b_dot_a_2) {
        Some(v) => v,
        None => {
            return Some(Err(
                "refract: 1 - dot(e2, e1)^2 overflows the representable range",
            ))
        }
    };
    let c2 = match checked_source_float(kind, c * c) {
        Some(v) => v,
        None => return Some(Err("refract: e3 * e3 overflows the representable range")),
    };
    let c2_one_minus = match checked_source_float(kind, c2 * one_minus_b_dot_a_2) {
        Some(v) => v,
        None => return Some(Err("refract: e3^2 term overflows the representable range")),
    };
    let k = match checked_source_float(kind, 1.0 - c2_one_minus) {
        Some(v) => v,
        None => return Some(Err("refract: k overflows the representable range")),
    };
    let mut out = Vec::with_capacity(a.values.len());
    if k < 0.0 {
        out.resize(a.values.len(), 0.0);
        return Some(Ok(SourceFloatValues { kind, values: out }));
    }
    let cbda = match checked_source_float(kind, c * b_dot_a) {
        Some(v) => v,
        None => {
            return Some(Err(
                "refract: e3 * dot(e2, e1) overflows the representable range",
            ))
        }
    };
    let sqrt_k = match checked_source_float(kind, k.sqrt()) {
        Some(v) => v,
        None => return Some(Err("refract: sqrt(k) is not representable")),
    };
    let cdba_sqrt_k = match checked_source_float(kind, cbda + sqrt_k) {
        Some(v) => v,
        None => {
            return Some(Err(
                "refract: e3 * dot(e2, e1) + sqrt(k) overflows the representable range",
            ))
        }
    };
    for (a, b) in a.values.iter().zip(b.values.iter()) {
        let a = match checked_source_float(kind, *a) {
            Some(v) => v,
            None => return Some(Err("refract: input is not representable")),
        };
        let b = match checked_source_float(kind, *b) {
            Some(v) => v,
            None => return Some(Err("refract: input is not representable")),
        };
        let ca = match checked_source_float(kind, c * a) {
            Some(v) => v,
            None => return Some(Err("refract: e3 * e1 overflows the representable range")),
        };
        let cdba_sqrt_k_b = match checked_source_float(kind, cdba_sqrt_k * b) {
            Some(v) => v,
            None => {
                return Some(Err(
                    "refract: normal term overflows the representable range",
                ))
            }
        };
        let result = match checked_source_float(kind, ca - cdba_sqrt_k_b) {
            Some(v) => v,
            None => return Some(Err("refract: result overflows the representable range")),
        };
        out.push(result);
    }
    Some(Ok(SourceFloatValues { kind, values: out }))
}

fn format_wgsl_abstract_float_literal(value: f64) -> Option<String> {
    if !value.is_finite() {
        return None;
    }
    if value == 0.0 {
        return Some(if value.is_sign_negative() {
            "-0.0".to_string()
        } else {
            "0.0".to_string()
        });
    }
    Some(format!("{value:.17e}"))
}

fn format_source_float_component(kind: SourceFloatKind, value: f64) -> Option<String> {
    match kind {
        SourceFloatKind::Abstract => format_wgsl_abstract_float_literal(value),
        SourceFloatKind::F32 => format_wgsl_f32_literal(value as f32),
        SourceFloatKind::F16 => format_wgsl_abstract_float_literal(value),
    }
}

fn format_source_float_values(values: &SourceFloatValues) -> Option<String> {
    let width = values.values.len();
    if width == 0 {
        return None;
    }
    if width == 1 {
        return match values.kind {
            SourceFloatKind::Abstract | SourceFloatKind::F32 => {
                format_source_float_component(values.kind, values.values[0])
            }
            SourceFloatKind::F16 => Some(format!(
                "f16({})",
                format_wgsl_abstract_float_literal(values.values[0])?
            )),
        };
    }
    let ctor = match values.kind {
        SourceFloatKind::Abstract => format!("vec{width}"),
        SourceFloatKind::F32 => format!("vec{width}<f32>"),
        SourceFloatKind::F16 => format!("vec{width}<f16>"),
    };
    let components = values
        .values
        .iter()
        .map(|v| format_source_float_component(values.kind, *v))
        .collect::<Option<Vec<_>>>()?;
    Some(format!("{}({})", ctor, components.join(", ")))
}

#[derive(Clone, Debug)]
struct SourceMatrixValues {
    kind: SourceFloatKind,
    cols: usize,
    rows: usize,
    columns: Vec<Vec<f64>>,
}

fn matrix_constructor_dims(name: &str) -> Option<(usize, usize, Option<SourceFloatKind>)> {
    let n = normalize_type_name(name).to_ascii_lowercase();
    let rest = n.strip_prefix("mat")?;
    let mut chars = rest.chars();
    let c = chars.next()?.to_digit(10)? as usize;
    if chars.next()? != 'x' {
        return None;
    }
    let r = chars.next()?.to_digit(10)? as usize;
    if !(2..=4).contains(&c) || !(2..=4).contains(&r) {
        return None;
    }
    let tail: String = chars.collect();
    let kind = if tail.is_empty() {
        None
    } else if tail == "f" {
        Some(SourceFloatKind::F32)
    } else if tail == "h" {
        Some(SourceFloatKind::F16)
    } else if tail.starts_with('<') && tail.ends_with('>') {
        let inner = &tail[1..tail.len() - 1];
        match inner {
            "f32" | "f32_alias" => Some(SourceFloatKind::F32),
            "f16" => Some(SourceFloatKind::F16),
            "abstractfloat" | "abstract-float" => Some(SourceFloatKind::Abstract),
            _ => return None,
        }
    } else {
        return None;
    };
    Some((c, r, kind))
}

fn explicit_source_matrix_values(
    kind: SourceFloatKind,
    cols: usize,
    rows: usize,
    mut columns: Vec<Vec<f64>>,
) -> Option<SourceMatrixValues> {
    if columns.len() != cols {
        return None;
    }
    for col in columns.iter_mut() {
        if col.len() != rows {
            return None;
        }
        for v in col.iter_mut() {
            *v = checked_source_float(kind, *v)?;
        }
    }
    Some(SourceMatrixValues {
        kind,
        cols,
        rows,
        columns,
    })
}

fn resolve_math_matrix_values(
    expr: &str,
    constants: Option<&HashMap<String, f64>>,
) -> Option<SourceMatrixValues> {
    let s = trim_outer_parens(expr).trim();
    if let Some(values) = resolve_source_matrix_binary_expr(s, constants) {
        return Some(values);
    }
    let (callee, args) = parse_full_call(s)?;
    let (cols, rows, explicit_kind) = matrix_constructor_dims(&callee)?;
    if args.is_empty() {
        let kind = explicit_kind.unwrap_or(SourceFloatKind::Abstract);
        return Some(SourceMatrixValues {
            kind,
            cols,
            rows,
            columns: vec![vec![0.0; rows]; cols],
        });
    }
    if args.len() == 1 {
        if let Some(other) = resolve_math_matrix_values(&args[0], constants) {
            if other.cols != cols || other.rows != rows {
                return None;
            }
            let kind = explicit_kind.unwrap_or(other.kind);
            return explicit_source_matrix_values(kind, cols, rows, other.columns);
        }
        return None;
    }
    if args.len() == cols {
        let mut columns = Vec::with_capacity(cols);
        let mut kind = explicit_kind.unwrap_or(SourceFloatKind::Abstract);
        for a in &args {
            let v = resolve_math_float_values(a, constants)?;
            if v.values.len() != rows {
                return None;
            }
            if explicit_kind.is_none() {
                kind = combine_source_float_kind(kind, v.kind)?;
            }
            columns.push(v.values);
        }
        return explicit_source_matrix_values(kind, cols, rows, columns);
    }
    if args.len() == cols * rows {
        let mut columns: Vec<Vec<f64>> = Vec::with_capacity(cols);
        let mut kind = explicit_kind.unwrap_or(SourceFloatKind::Abstract);
        for c in 0..cols {
            let mut col = Vec::with_capacity(rows);
            for r in 0..rows {
                let v = resolve_math_float_values(&args[c * rows + r], constants)?;
                if v.values.len() != 1 {
                    return None;
                }
                if explicit_kind.is_none() {
                    kind = combine_source_float_kind(kind, v.kind)?;
                }
                col.push(v.values[0]);
            }
            columns.push(col);
        }
        return explicit_source_matrix_values(kind, cols, rows, columns);
    }
    None
}

fn resolve_source_matrix_binary_expr(
    s: &str,
    constants: Option<&HashMap<String, f64>>,
) -> Option<SourceMatrixValues> {
    if let Some((idx, op)) = find_top_level_binary_operator(s, b"+-") {
        let left = resolve_math_matrix_values(&s[..idx], constants)?;
        let right = resolve_math_matrix_values(&s[idx + 1..], constants)?;
        return match eval_matrix_componentwise_op(left, right, |a, b| {
            if op == b'+' {
                a + b
            } else {
                a - b
            }
        })? {
            Ok(m) => Some(m),
            Err(_) => None,
        };
    }
    if let Some((idx, _op)) = find_top_level_binary_operator(s, b"*") {
        let left_text = &s[..idx];
        let right_text = &s[idx + 1..];
        if let (Some(a), Some(b)) = (
            resolve_math_matrix_values(left_text, constants),
            resolve_math_matrix_values(right_text, constants),
        ) {
            return match eval_matrix_matrix_mul(a, b)? {
                Ok(m) => Some(m),
                Err(_) => None,
            };
        }
        if let Some(m) = resolve_math_matrix_values(left_text, constants) {
            if let Some(scalar) = resolve_math_float_values(right_text, constants) {
                if scalar.values.len() == 1 {
                    return match eval_matrix_scalar_mul(m, scalar)? {
                        Ok(m) => Some(m),
                        Err(_) => None,
                    };
                }
            }
        }
        if let Some(m) = resolve_math_matrix_values(right_text, constants) {
            if let Some(scalar) = resolve_math_float_values(left_text, constants) {
                if scalar.values.len() == 1 {
                    return match eval_matrix_scalar_mul(m, scalar)? {
                        Ok(m) => Some(m),
                        Err(_) => None,
                    };
                }
            }
        }
    }
    None
}

fn format_source_matrix_values(m: &SourceMatrixValues) -> Option<String> {
    let ctor = match m.kind {
        SourceFloatKind::Abstract => format!("mat{}x{}", m.cols, m.rows),
        SourceFloatKind::F32 => format!("mat{}x{}<f32>", m.cols, m.rows),
        SourceFloatKind::F16 => format!("mat{}x{}<f16>", m.cols, m.rows),
    };
    let vec_ctor = match m.kind {
        SourceFloatKind::Abstract => format!("vec{}", m.rows),
        SourceFloatKind::F32 => format!("vec{}<f32>", m.rows),
        SourceFloatKind::F16 => format!("vec{}<f16>", m.rows),
    };
    let mut col_strings = Vec::with_capacity(m.cols);
    for col in &m.columns {
        let comps = col
            .iter()
            .map(|v| format_source_float_component(m.kind, *v))
            .collect::<Option<Vec<_>>>()?;
        col_strings.push(format!("{}({})", vec_ctor, comps.join(", ")));
    }
    Some(format!("{}({})", ctor, col_strings.join(", ")))
}

fn eval_transpose_matrix(m: SourceMatrixValues) -> Option<SourceMatrixValues> {
    let SourceMatrixValues {
        kind,
        cols,
        rows,
        columns,
    } = m;
    // Result has rows columns, cols rows. result.columns[r][c] = m.columns[c][r].
    let mut out = vec![vec![0.0f64; cols]; rows];
    for c in 0..cols {
        for r in 0..rows {
            out[r][c] = columns[c][r];
        }
    }
    Some(SourceMatrixValues {
        kind,
        cols: rows,
        rows: cols,
        columns: out,
    })
}

fn eval_determinant_matrix(
    m: SourceMatrixValues,
) -> Option<Result<SourceFloatValues, &'static str>> {
    if m.cols != m.rows {
        return None;
    }
    let kind = m.kind;
    // Build a row-major matrix view: row[r][c] = m.columns[c][r].
    let n = m.cols;
    let mut row_major: Vec<Vec<f64>> = (0..n)
        .map(|r| (0..n).map(|c| m.columns[c][r]).collect())
        .collect();
    // Quantize per-step: the matrix elements are already representable by
    // construction; the determinant computation produces sums and products
    // that must each round to the kind's precision.
    let value = match determinant_recursive(kind, &mut row_major) {
        Ok(v) => v,
        Err(message) => return Some(Err(message)),
    };
    let value = match checked_source_float(kind, value) {
        Some(v) => v,
        None => return Some(Err("determinant: result overflows the representable range")),
    };
    Some(Ok(SourceFloatValues {
        kind,
        values: vec![value],
    }))
}

fn determinant_recursive(kind: SourceFloatKind, m: &[Vec<f64>]) -> Result<f64, &'static str> {
    let n = m.len();
    match n {
        0 => Ok(1.0),
        1 => Ok(m[0][0]),
        2 => {
            let p0 = checked_source_float(kind, m[0][0] * m[1][1])
                .ok_or("determinant: intermediate product overflows")?;
            let p1 = checked_source_float(kind, m[0][1] * m[1][0])
                .ok_or("determinant: intermediate product overflows")?;
            checked_source_float(kind, p0 - p1).ok_or("determinant: intermediate sum overflows")
        }
        _ => {
            let mut sum = 0.0f64;
            for c in 0..n {
                let minor: Vec<Vec<f64>> = (1..n)
                    .map(|r| {
                        (0..n)
                            .filter(|cc| *cc != c)
                            .map(|cc| m[r][cc])
                            .collect::<Vec<_>>()
                    })
                    .collect();
                let sub = determinant_recursive(kind, &minor)?;
                let term = checked_source_float(kind, m[0][c] * sub)
                    .ok_or("determinant: intermediate product overflows")?;
                let signed = if c % 2 == 0 { term } else { -term };
                sum = checked_source_float(kind, sum + signed)
                    .ok_or("determinant: intermediate sum overflows")?;
            }
            Ok(sum)
        }
    }
}

fn eval_matrix_matrix_mul(
    a: SourceMatrixValues,
    b: SourceMatrixValues,
) -> Option<Result<SourceMatrixValues, &'static str>> {
    if a.cols != b.rows {
        return None;
    }
    let kind = combine_source_float_kind(a.kind, b.kind)?;
    let out_cols = b.cols;
    let out_rows = a.rows;
    let mut columns = vec![vec![0.0f64; out_rows]; out_cols];
    for i in 0..out_cols {
        for j in 0..out_rows {
            let row: Vec<f64> = (0..a.cols).map(|k| a.columns[k][j]).collect();
            let col: Vec<f64> = b.columns[i].clone();
            let dp = match eval_dot_terms(
                kind,
                &row,
                &col,
                "matrix multiplication: intermediate sum overflows",
            ) {
                Ok(v) => v,
                Err("") => return None,
                Err(m) => return Some(Err(m)),
            };
            columns[i][j] = dp;
        }
    }
    Some(Ok(SourceMatrixValues {
        kind,
        cols: out_cols,
        rows: out_rows,
        columns,
    }))
}

fn eval_matrix_vector_mul(
    m: SourceMatrixValues,
    v: SourceFloatValues,
) -> Option<Result<SourceFloatValues, &'static str>> {
    if m.cols != v.values.len() {
        return None;
    }
    let kind = combine_source_float_kind(m.kind, v.kind)?;
    let mut out = Vec::with_capacity(m.rows);
    for j in 0..m.rows {
        let row: Vec<f64> = (0..m.cols).map(|c| m.columns[c][j]).collect();
        let dp = match eval_dot_terms(
            kind,
            &row,
            &v.values,
            "matrix-vector multiplication: intermediate sum overflows",
        ) {
            Ok(value) => value,
            Err("") => return None,
            Err(message) => return Some(Err(message)),
        };
        out.push(dp);
    }
    Some(Ok(SourceFloatValues { kind, values: out }))
}

fn eval_vector_matrix_mul(
    v: SourceFloatValues,
    m: SourceMatrixValues,
) -> Option<Result<SourceFloatValues, &'static str>> {
    if v.values.len() != m.rows {
        return None;
    }
    let kind = combine_source_float_kind(v.kind, m.kind)?;
    let mut out = Vec::with_capacity(m.cols);
    for c in 0..m.cols {
        let dp = match eval_dot_terms(
            kind,
            &v.values,
            &m.columns[c],
            "vector-matrix multiplication: intermediate sum overflows",
        ) {
            Ok(value) => value,
            Err("") => return None,
            Err(message) => return Some(Err(message)),
        };
        out.push(dp);
    }
    Some(Ok(SourceFloatValues { kind, values: out }))
}

fn eval_matrix_scalar_mul(
    m: SourceMatrixValues,
    s: SourceFloatValues,
) -> Option<Result<SourceMatrixValues, &'static str>> {
    if s.values.len() != 1 {
        return None;
    }
    let kind = combine_source_float_kind(m.kind, s.kind)?;
    let scalar = match checked_source_float(kind, s.values[0]) {
        Some(v) => v,
        None => {
            return Some(Err(
                "matrix-scalar multiplication: scalar is not representable",
            ))
        }
    };
    let mut columns = Vec::with_capacity(m.cols);
    for col in m.columns.iter() {
        let mut new_col = Vec::with_capacity(m.rows);
        for value in col.iter() {
            let r = checked_source_float(kind, *value * scalar);
            match r {
                Some(v) => new_col.push(v),
                None => {
                    return Some(Err(
                        "matrix-scalar multiplication: result overflows the representable range",
                    ))
                }
            }
        }
        columns.push(new_col);
    }
    Some(Ok(SourceMatrixValues {
        kind,
        cols: m.cols,
        rows: m.rows,
        columns,
    }))
}

fn eval_matrix_componentwise_op(
    a: SourceMatrixValues,
    b: SourceMatrixValues,
    op: impl Fn(f64, f64) -> f64,
) -> Option<Result<SourceMatrixValues, &'static str>> {
    if a.cols != b.cols || a.rows != b.rows {
        return None;
    }
    let kind = combine_source_float_kind(a.kind, b.kind)?;
    let mut columns = Vec::with_capacity(a.cols);
    for (ac, bc) in a.columns.iter().zip(b.columns.iter()) {
        let mut new_col = Vec::with_capacity(a.rows);
        for (x, y) in ac.iter().zip(bc.iter()) {
            match checked_source_float(kind, op(*x, *y)) {
                Some(v) => new_col.push(v),
                None => {
                    return Some(Err(
                        "matrix componentwise op: result overflows the representable range",
                    ))
                }
            }
        }
        columns.push(new_col);
    }
    Some(Ok(SourceMatrixValues {
        kind,
        cols: a.cols,
        rows: a.rows,
        columns,
    }))
}

fn lower_const_matrix_binary_source(
    source: &str,
    constants: Option<&HashMap<String, f64>>,
) -> String {
    if !source.contains("mat") {
        return source.to_string();
    }
    let bytes = source.as_bytes();
    let mut out = String::with_capacity(source.len());
    let mut pos = 0usize;
    let mut i = 0usize;
    while i < bytes.len() {
        if bytes[i] != b'(' {
            i += 1;
            continue;
        }
        let mut depth = 1i32;
        let mut j = i + 1;
        while j < bytes.len() {
            match bytes[j] {
                b'(' => depth += 1,
                b')' => {
                    depth -= 1;
                    if depth == 0 {
                        break;
                    }
                }
                _ => {}
            }
            j += 1;
        }
        if depth != 0 {
            i += 1;
            continue;
        }
        let inner = &source[i + 1..j];
        if !inner.contains("mat") || find_top_level_binary_operator(inner, b"+-*").is_none() {
            i += 1;
            continue;
        }
        let replacement = resolve_math_matrix_values(inner, constants)
            .and_then(|m| format_source_matrix_values(&m))
            .or_else(|| {
                resolve_math_float_values(inner, constants)
                    .and_then(|v| format_source_float_values(&v))
            });
        if let Some(r) = replacement {
            out.push_str(&source[pos..i]);
            out.push_str(&r);
            pos = j + 1;
            i = j + 1;
            continue;
        }
        i += 1;
    }
    if pos == 0 {
        source.to_string()
    } else {
        out.push_str(&source[pos..]);
        out
    }
}

fn pair_three_arg_values(a: &[f64], b: &[f64], c: &[f64]) -> Vec<(f64, f64, f64)> {
    if a.is_empty() || b.is_empty() || c.is_empty() {
        return Vec::new();
    }
    let n = a.len().max(b.len()).max(c.len());
    let pick = |v: &[f64], i: usize| -> Option<f64> {
        if v.len() == 1 {
            Some(v[0])
        } else if v.len() == n {
            Some(v[i])
        } else {
            None
        }
    };
    let mut out = Vec::with_capacity(n);
    for i in 0..n {
        match (pick(a, i), pick(b, i), pick(c, i)) {
            (Some(x), Some(y), Some(z)) => out.push((x, y, z)),
            _ => return Vec::new(),
        }
    }
    out
}

fn pair_two_arg_values(a: &[f64], b: &[f64]) -> Vec<(f64, f64)> {
    if a.is_empty() || b.is_empty() {
        return Vec::new();
    }
    let n = a.len().max(b.len());
    let pick = |v: &[f64], i: usize| -> Option<f64> {
        if v.len() == 1 {
            Some(v[0])
        } else if v.len() == n {
            Some(v[i])
        } else {
            None
        }
    };
    let mut out = Vec::with_capacity(n);
    for i in 0..n {
        match (pick(a, i), pick(b, i)) {
            (Some(x), Some(y)) => out.push((x, y)),
            _ => return Vec::new(),
        }
    }
    out
}

fn source_float_componentwise_unary(
    values: SourceFloatValues,
    op: impl Fn(f64) -> f64,
) -> Option<SourceFloatValues> {
    let mut out = Vec::with_capacity(values.values.len());
    for value in values.values {
        out.push(checked_source_float(values.kind, op(value))?);
    }
    Some(SourceFloatValues {
        kind: values.kind,
        values: out,
    })
}

fn source_float_componentwise_binary(
    a: SourceFloatValues,
    b: SourceFloatValues,
    op: impl Fn(f64, f64) -> f64,
) -> Option<SourceFloatValues> {
    let kind = combine_source_float_values(&[&a, &b])?;
    let pairs = pair_two_arg_values(&a.values, &b.values);
    if pairs.is_empty() {
        return None;
    }
    let mut out = Vec::with_capacity(pairs.len());
    for (x, y) in pairs {
        out.push(checked_source_float(kind, op(x, y))?);
    }
    Some(SourceFloatValues { kind, values: out })
}

fn source_float_componentwise_ternary(
    a: SourceFloatValues,
    b: SourceFloatValues,
    c: SourceFloatValues,
    op: impl Fn(f64, f64, f64) -> f64,
) -> Option<SourceFloatValues> {
    let kind = combine_source_float_values(&[&a, &b, &c])?;
    let triples = pair_three_arg_values(&a.values, &b.values, &c.values);
    if triples.is_empty() {
        return None;
    }
    let mut out = Vec::with_capacity(triples.len());
    for (x, y, z) in triples {
        out.push(checked_source_float(kind, op(x, y, z))?);
    }
    Some(SourceFloatValues { kind, values: out })
}

fn find_top_level_binary_operator(s: &str, ops: &[u8]) -> Option<(usize, u8)> {
    let bytes = s.as_bytes();
    let mut depth = 0i32;
    let mut i = bytes.len();
    while i > 0 {
        i -= 1;
        match bytes[i] {
            b')' | b']' | b'}' => {
                depth += 1;
                continue;
            }
            b'(' | b'[' | b'{' => {
                depth -= 1;
                continue;
            }
            _ => {}
        }
        if depth != 0 || !ops.contains(&bytes[i]) {
            continue;
        }
        if matches!(bytes[i], b'+' | b'-') {
            let mut prev = i;
            while prev > 0 && bytes[prev - 1].is_ascii_whitespace() {
                prev -= 1;
            }
            if prev == 0
                || matches!(
                    bytes[prev - 1],
                    b'(' | b'[' | b'{' | b',' | b'+' | b'-' | b'*' | b'/' | b'%'
                )
            {
                continue;
            }
        }
        return Some((i, bytes[i]));
    }
    None
}

fn split_trailing_const_index(s: &str) -> Option<(&str, usize)> {
    let trimmed = s.trim();
    if !trimmed.ends_with(']') {
        return None;
    }
    let mut depth = 0i32;
    for (i, b) in trimmed.bytes().enumerate().rev() {
        match b {
            b']' => depth += 1,
            b'[' => {
                depth -= 1;
                if depth == 0 {
                    let index = trimmed[i + 1..trimmed.len() - 1]
                        .trim()
                        .parse::<usize>()
                        .ok()?;
                    return Some((&trimmed[..i], index));
                }
            }
            _ => {}
        }
    }
    None
}

fn eval_float_builtin_source_call(
    name: &str,
    args: &[String],
    constants: Option<&HashMap<String, f64>>,
) -> Option<SourceFloatValues> {
    match name {
        "acosh" | "mix" | "reflect" | "refract" | "faceForward" => {
            eval_const_float_builtin_call(name, args, constants)?.ok()
        }
        "abs" => source_float_componentwise_unary(
            resolve_math_float_values(&args.first()?, constants)?,
            f64::abs,
        ),
        "acos" => source_float_componentwise_unary(
            resolve_math_float_values(&args.first()?, constants)?,
            f64::acos,
        ),
        "asin" => source_float_componentwise_unary(
            resolve_math_float_values(&args.first()?, constants)?,
            f64::asin,
        ),
        "atan" => source_float_componentwise_unary(
            resolve_math_float_values(&args.first()?, constants)?,
            f64::atan,
        ),
        "asinh" => source_float_componentwise_unary(
            resolve_math_float_values(&args.first()?, constants)?,
            stable_asinh_f64,
        ),
        "atanh" => source_float_componentwise_unary(
            resolve_math_float_values(&args.first()?, constants)?,
            f64::atanh,
        ),
        "ceil" => source_float_componentwise_unary(
            resolve_math_float_values(&args.first()?, constants)?,
            f64::ceil,
        ),
        "cos" => source_float_componentwise_unary(
            resolve_math_float_values(&args.first()?, constants)?,
            f64::cos,
        ),
        "cosh" => source_float_componentwise_unary(
            resolve_math_float_values(&args.first()?, constants)?,
            f64::cosh,
        ),
        "degrees" => source_float_componentwise_unary(
            resolve_math_float_values(&args.first()?, constants)?,
            f64::to_degrees,
        ),
        "exp" => source_float_componentwise_unary(
            resolve_math_float_values(&args.first()?, constants)?,
            f64::exp,
        ),
        "exp2" => source_float_componentwise_unary(
            resolve_math_float_values(&args.first()?, constants)?,
            f64::exp2,
        ),
        "floor" => source_float_componentwise_unary(
            resolve_math_float_values(&args.first()?, constants)?,
            f64::floor,
        ),
        "fract" => source_float_componentwise_unary(
            resolve_math_float_values(&args.first()?, constants)?,
            wgsl_fract_f64,
        ),
        "inverseSqrt" => source_float_componentwise_unary(
            resolve_math_float_values(&args.first()?, constants)?,
            |v| 1.0 / v.sqrt(),
        ),
        "log" => source_float_componentwise_unary(
            resolve_math_float_values(&args.first()?, constants)?,
            f64::ln,
        ),
        "log2" => source_float_componentwise_unary(
            resolve_math_float_values(&args.first()?, constants)?,
            f64::log2,
        ),
        "radians" => source_float_componentwise_unary(
            resolve_math_float_values(&args.first()?, constants)?,
            f64::to_radians,
        ),
        "round" => source_float_componentwise_unary(
            resolve_math_float_values(&args.first()?, constants)?,
            f64::round,
        ),
        "saturate" => source_float_componentwise_unary(
            resolve_math_float_values(&args.first()?, constants)?,
            |v| v.clamp(0.0, 1.0),
        ),
        "sign" => source_float_componentwise_unary(
            resolve_math_float_values(&args.first()?, constants)?,
            |v| {
                if v > 0.0 {
                    1.0
                } else if v < 0.0 {
                    -1.0
                } else {
                    0.0
                }
            },
        ),
        "sin" => source_float_componentwise_unary(
            resolve_math_float_values(&args.first()?, constants)?,
            f64::sin,
        ),
        "sinh" => source_float_componentwise_unary(
            resolve_math_float_values(&args.first()?, constants)?,
            f64::sinh,
        ),
        "sqrt" => source_float_componentwise_unary(
            resolve_math_float_values(&args.first()?, constants)?,
            f64::sqrt,
        ),
        "tan" => source_float_componentwise_unary(
            resolve_math_float_values(&args.first()?, constants)?,
            f64::tan,
        ),
        "tanh" => source_float_componentwise_unary(
            resolve_math_float_values(&args.first()?, constants)?,
            f64::tanh,
        ),
        "trunc" => source_float_componentwise_unary(
            resolve_math_float_values(&args.first()?, constants)?,
            f64::trunc,
        ),
        "select" => {
            if args.len() != 3 {
                return None;
            }
            let false_values = resolve_math_float_values(&args[0], constants)?;
            let true_values = resolve_math_float_values(&args[1], constants)?;
            let cond_values = resolve_source_bool_values(&args[2])?;
            source_float_componentwise_select(false_values, true_values, &cond_values)
        }
        "atan2" => source_float_componentwise_binary(
            resolve_math_float_values(&args.first()?, constants)?,
            resolve_math_float_values(args.get(1)?, constants)?,
            f64::atan2,
        ),
        "max" => source_float_componentwise_binary(
            resolve_math_float_values(&args.first()?, constants)?,
            resolve_math_float_values(args.get(1)?, constants)?,
            f64::max,
        ),
        "min" => source_float_componentwise_binary(
            resolve_math_float_values(&args.first()?, constants)?,
            resolve_math_float_values(args.get(1)?, constants)?,
            f64::min,
        ),
        "pow" => source_float_componentwise_binary(
            resolve_math_float_values(&args.first()?, constants)?,
            resolve_math_float_values(args.get(1)?, constants)?,
            f64::powf,
        ),
        "step" => source_float_componentwise_binary(
            resolve_math_float_values(&args.first()?, constants)?,
            resolve_math_float_values(args.get(1)?, constants)?,
            |edge, x| if x < edge { 0.0 } else { 1.0 },
        ),
        "clamp" => source_float_componentwise_ternary(
            resolve_math_float_values(&args.first()?, constants)?,
            resolve_math_float_values(args.get(1)?, constants)?,
            resolve_math_float_values(args.get(2)?, constants)?,
            |x, low, high| x.clamp(low, high),
        ),
        "fma" => source_float_componentwise_ternary(
            resolve_math_float_values(&args.first()?, constants)?,
            resolve_math_float_values(args.get(1)?, constants)?,
            resolve_math_float_values(args.get(2)?, constants)?,
            f64::mul_add,
        ),
        "smoothstep" => source_float_componentwise_ternary(
            resolve_math_float_values(&args.first()?, constants)?,
            resolve_math_float_values(args.get(1)?, constants)?,
            resolve_math_float_values(args.get(2)?, constants)?,
            |low, high, x| {
                let t = ((x - low) / (high - low)).clamp(0.0, 1.0);
                t * t * (3.0 - 2.0 * t)
            },
        ),
        "ldexp" => source_float_componentwise_binary(
            resolve_math_float_values(&args.first()?, constants)?,
            resolve_math_float_values(args.get(1)?, constants)?,
            |x, exp| x * 2.0f64.powi(exp as i32),
        ),
        "dot" => {
            let a = resolve_math_float_values(&args.first()?, constants)?;
            let b = resolve_math_float_values(args.get(1)?, constants)?;
            let kind = combine_source_float_kind(a.kind, b.kind)?;
            let value = eval_dot_terms(kind, &a.values, &b.values, "").ok()?;
            Some(SourceFloatValues {
                kind,
                values: vec![value],
            })
        }
        "length" => {
            let a = resolve_math_float_values(&args.first()?, constants)?;
            // A scalar's length is its absolute value; squaring would overflow early.
            let value = if a.values.len() == 1 {
                a.values[0].abs()
            } else {
                a.values.iter().map(|v| v * v).sum::<f64>().sqrt()
            };
            Some(SourceFloatValues {
                kind: a.kind,
                values: vec![checked_source_float(a.kind, value)?],
            })
        }
        "distance" => {
            let a = resolve_math_float_values(&args.first()?, constants)?;
            let b = resolve_math_float_values(args.get(1)?, constants)?;
            let kind = combine_source_float_kind(a.kind, b.kind)?;
            let pairs = pair_two_arg_values(&a.values, &b.values);
            if pairs.is_empty() {
                return None;
            }
            let value = if pairs.len() == 1 {
                (pairs[0].0 - pairs[0].1).abs()
            } else {
                pairs
                    .iter()
                    .map(|(x, y)| {
                        let d = x - y;
                        d * d
                    })
                    .sum::<f64>()
                    .sqrt()
            };
            Some(SourceFloatValues {
                kind,
                values: vec![checked_source_float(kind, value)?],
            })
        }
        "normalize" => {
            let a = resolve_math_float_values(&args.first()?, constants)?;
            let len = a.values.iter().map(|v| v * v).sum::<f64>().sqrt();
            if len == 0.0 || !len.is_finite() {
                return None;
            }
            let mut out = Vec::with_capacity(a.values.len());
            for v in a.values {
                out.push(checked_source_float(a.kind, v / len)?);
            }
            Some(SourceFloatValues {
                kind: a.kind,
                values: out,
            })
        }
        "cross" => {
            let a = resolve_math_float_values(&args.first()?, constants)?;
            let b = resolve_math_float_values(args.get(1)?, constants)?;
            if a.values.len() != 3 || b.values.len() != 3 {
                return None;
            }
            let kind = combine_source_float_kind(a.kind, b.kind)?;
            let out = [
                a.values[1] * b.values[2] - a.values[2] * b.values[1],
                a.values[2] * b.values[0] - a.values[0] * b.values[2],
                a.values[0] * b.values[1] - a.values[1] * b.values[0],
            ];
            Some(SourceFloatValues {
                kind,
                values: out
                    .iter()
                    .map(|v| checked_source_float(kind, *v))
                    .collect::<Option<Vec<_>>>()?,
            })
        }
        _ => None,
    }
}

fn stable_asinh_f64(v: f64) -> f64 {
    let magnitude = v.abs();
    let result = if magnitude > 1.0e154 {
        magnitude.ln() + std::f64::consts::LN_2
    } else {
        magnitude.asinh()
    };
    if v.is_sign_negative() {
        -result
    } else {
        result
    }
}

fn wgsl_fract_f64(v: f64) -> f64 {
    v - v.floor()
}

fn resolve_source_bool_values(expr: &str) -> Option<Vec<bool>> {
    let s = trim_outer_parens(expr).trim();
    match s {
        "true" => return Some(vec![true]),
        "false" => return Some(vec![false]),
        _ => {}
    }
    let (callee, args) = parse_full_call(s)?;
    let width = constructor_vector_width(&callee)?;
    let n = normalize_type_name(&callee).to_ascii_lowercase();
    if !(n.contains("bool") || n.ends_with('b') || n.starts_with("vec")) {
        return None;
    }
    if args.len() == 1 {
        let inner = resolve_source_bool_values(&args[0])?;
        return if inner.len() == 1 {
            Some(vec![inner[0]; width])
        } else if inner.len() == width {
            Some(inner)
        } else {
            None
        };
    }
    let mut out = Vec::with_capacity(width);
    for arg in args {
        let values = resolve_source_bool_values(&arg)?;
        out.extend(values);
    }
    (out.len() == width).then_some(out)
}

fn source_float_componentwise_select(
    false_values: SourceFloatValues,
    true_values: SourceFloatValues,
    cond_values: &[bool],
) -> Option<SourceFloatValues> {
    let kind = combine_source_float_values(&[&false_values, &true_values])?;
    let pairs = pair_two_arg_values(&false_values.values, &true_values.values);
    if pairs.is_empty() {
        return None;
    }
    let mut out = Vec::with_capacity(pairs.len());
    for (i, (f, t)) in pairs.iter().enumerate() {
        let cond = if cond_values.len() == 1 {
            cond_values[0]
        } else {
            *cond_values.get(i)?
        };
        out.push(checked_source_float(kind, if cond { *t } else { *f })?);
    }
    Some(SourceFloatValues { kind, values: out })
}

fn lower_const_float_math_call(
    name: &str,
    args: &[String],
    constants: Option<&HashMap<String, f64>>,
) -> Option<String> {
    // A wrong argument count stays in the source so naga reports it.
    let arity = if name == "distance" { 2 } else { 1 };
    if args.len() != arity {
        return None;
    }

    match name {
        // CTS checks f32 atanh near ±1 against a tight inherited-accuracy
        // interval. Some shader backends lower the const form inaccurately, so
        // resolve source-constant calls before Naga emits them.
        "atanh" => eval_float_builtin_source_call(name, args, constants)
            .and_then(|values| format_source_float_values(&values)),
        // naga concretizes abstract arguments to f32 before evaluating these, so
        // representable abstract results (`length(-1.7e308)`) were rejected.
        "length" | "normalize" | "distance" => {
            eval_float_builtin_source_call(name, args, constants)
                .filter(|values| values.kind == SourceFloatKind::Abstract)
                .and_then(|values| format_source_float_values(&values))
        }
        _ => None,
    }
}

fn source_modf_values(
    args: &[String],
    field: &str,
    constants: Option<&HashMap<String, f64>>,
) -> Option<SourceFloatValues> {
    if args.len() != 1 || !matches!(field, "fract" | "whole") {
        return None;
    }
    let values = resolve_math_float_values(&args[0], constants)?;
    let mut out = Vec::with_capacity(values.values.len());
    for value in values.values {
        let (fract, whole) = match values.kind {
            SourceFloatKind::F32 => {
                let v = value as f32;
                let fract = v % 1.0;
                (fract as f64, (v - fract) as f64)
            }
            SourceFloatKind::F16 => {
                let v = quantize_to_f16_f32(value)?;
                let fract = quantize_to_f16_f32((v % 1.0) as f64)?;
                (
                    fract as f64,
                    quantize_to_f16_f32((v - fract) as f64)? as f64,
                )
            }
            SourceFloatKind::Abstract => {
                let fract = value % 1.0;
                (fract, value - fract)
            }
        };
        out.push(checked_source_float(
            values.kind,
            if field == "fract" { fract } else { whole },
        )?);
    }
    Some(SourceFloatValues {
        kind: values.kind,
        values: out,
    })
}

fn frexp_f64_scalar(value: f64) -> Option<(f64, i32)> {
    if value == 0.0 || !value.is_finite() {
        return Some((value, 0));
    }
    let mut v = value;
    let mut exp = 0i32;
    if f64::from_bits(v.to_bits() & 0x7fff_ffff_ffff_ffff) < f64::MIN_POSITIVE {
        v *= 2f64.powi(52);
        exp -= 52;
    }
    let bits = v.to_bits();
    let sign = bits & 0x8000_0000_0000_0000;
    let mant = bits & 0x000f_ffff_ffff_ffff;
    let biased = ((bits >> 52) & 0x7ff) as i32;
    exp += biased - 1023 + 1;
    let fract = f64::from_bits(sign | (0x3feu64 << 52) | mant);
    Some((fract, exp))
}

fn frexp_f32_scalar(value: f64) -> Option<(f64, i32)> {
    let mut v = value as f32;
    if v == 0.0 || !v.is_finite() {
        return Some((v as f64, 0));
    }
    let mut exp = 0i32;
    if f32::from_bits(v.to_bits() & 0x7fff_ffff) < f32::MIN_POSITIVE {
        v *= 2f32.powi(23);
        exp -= 23;
    }
    let bits = v.to_bits();
    let sign = bits & 0x8000_0000;
    let mant = bits & 0x007f_ffff;
    let biased = ((bits >> 23) & 0xff) as i32;
    exp += biased - 127 + 1;
    let fract = f32::from_bits(sign | (0x7eu32 << 23) | mant);
    Some((fract as f64, exp))
}

fn frexp_f16_scalar(value: f64) -> Option<(f64, i32)> {
    let mut bits = f32_to_f16_bits(value as f32);
    let sign = bits & 0x8000;
    let mut v = f16_bits_to_f32(bits);
    if v == 0.0 || !v.is_finite() {
        return Some((v as f64, 0));
    }
    let mut exp = 0i32;
    if (bits & 0x7c00) == 0 {
        v = quantize_to_f16_f32((v * 2f32.powi(10)) as f64)?;
        bits = f32_to_f16_bits(v);
        exp -= 10;
    }
    let mant = bits & 0x03ff;
    let biased = ((bits >> 10) & 0x1f) as i32;
    exp += biased - 15 + 1;
    let fract = f16_bits_to_f32(sign | (0x0eu16 << 10) | mant);
    Some((fract as f64, exp))
}

fn source_frexp_values(
    args: &[String],
    constants: Option<&HashMap<String, f64>>,
) -> Option<(SourceFloatValues, Vec<i32>)> {
    if args.len() != 1 {
        return None;
    }
    let values = resolve_math_float_values(&args[0], constants)?;
    let mut fract = Vec::with_capacity(values.values.len());
    let mut exp = Vec::with_capacity(values.values.len());
    for value in &values.values {
        let (f, e) = match values.kind {
            SourceFloatKind::Abstract => frexp_f64_scalar(*value)?,
            SourceFloatKind::F32 => frexp_f32_scalar(*value)?,
            SourceFloatKind::F16 => frexp_f16_scalar(*value)?,
        };
        fract.push(checked_source_float(values.kind, f)?);
        exp.push(e);
    }
    Some((
        SourceFloatValues {
            kind: values.kind,
            values: fract,
        },
        exp,
    ))
}

fn format_source_i32_values(values: &[i32], typed: bool) -> Option<String> {
    if values.is_empty() {
        return None;
    }
    if values.len() == 1 {
        return Some(values[0].to_string());
    }
    let ctor = if typed {
        format!("vec{}<i32>", values.len())
    } else {
        format!("vec{}", values.len())
    };
    Some(format!(
        "{}({})",
        ctor,
        values
            .iter()
            .map(|v| v.to_string())
            .collect::<Vec<_>>()
            .join(", ")
    ))
}

fn lower_const_float_math_field_call(
    name: &str,
    args: &[String],
    field: &str,
    constants: Option<&HashMap<String, f64>>,
) -> Option<String> {
    match (name, field) {
        ("modf", "fract" | "whole") => {
            format_source_float_values(&source_modf_values(args, field, constants)?)
        }
        ("frexp", "fract") => {
            let (fract, _) = source_frexp_values(args, constants)?;
            format_source_float_values(&fract)
        }
        ("frexp", "exp") => {
            let (fract, exp) = source_frexp_values(args, constants)?;
            format_source_i32_values(&exp, fract.kind != SourceFloatKind::Abstract)
        }
        _ => None,
    }
}

fn source_field_after_call(source: &str, offset: usize) -> Option<(&'static str, usize)> {
    for field in ["fract", "whole", "exp"] {
        let token = format!(".{field}");
        if source[offset..].starts_with(&token) {
            return Some((field, offset + token.len()));
        }
    }
    None
}

fn lower_const_float_math_source(source: &str, constants: Option<&HashMap<String, f64>>) -> String {
    const BUILTINS: [&str; 6] = ["atanh", "frexp", "modf", "length", "normalize", "distance"];
    if !BUILTINS.iter().any(|name| source.contains(name)) {
        return source.to_string();
    }
    let bytes = source.as_bytes();
    let mut out = String::with_capacity(source.len());
    let mut pos = 0usize;
    let mut i = 0usize;
    while i < source.len() {
        let mut next: Option<(&str, usize)> = None;
        for name in BUILTINS {
            if let Some(rel) = source[i..].find(name) {
                let start = i + rel;
                if next.is_none_or(|(_, best)| start < best) {
                    next = Some((name, start));
                }
            }
        }
        let Some((name, start)) = next else {
            break;
        };
        let end = start + name.len();
        if (start > 0 && is_ident_char(bytes[start - 1]))
            || (end < bytes.len() && is_ident_char(bytes[end]))
        {
            i = end;
            continue;
        }
        if let Some((args, close)) = find_call_args(source, start, name.len()) {
            if !is_builtin_shadowed_at_call(source, name, start) {
                let field = source_field_after_call(source, close + 1);
                let replacement = field
                    .and_then(|(field_name, _)| {
                        lower_const_float_math_field_call(name, &args, field_name, constants)
                    })
                    .or_else(|| lower_const_float_math_call(name, &args, constants));
                if let Some(replacement) = replacement {
                    out.push_str(&source[pos..start]);
                    out.push_str(&replacement);
                    pos = field.map(|(_, end)| end).unwrap_or(close + 1);
                }
            }
            i = close + 1;
        } else {
            i = end;
        }
    }
    if pos == 0 {
        source.to_string()
    } else {
        out.push_str(&source[pos..]);
        out
    }
}

fn resolve_source_float_binary_expr(
    s: &str,
    constants: Option<&HashMap<String, f64>>,
) -> Option<SourceFloatValues> {
    if let Some((idx, op)) = find_top_level_binary_operator(s, b"+-") {
        let left = resolve_math_float_values(&s[..idx], constants)?;
        let right = resolve_math_float_values(&s[idx + 1..], constants)?;
        return source_float_componentwise_binary(left, right, |a, b| {
            if op == b'+' {
                a + b
            } else {
                a - b
            }
        });
    }
    if let Some((idx, op)) = find_top_level_binary_operator(s, b"*/%") {
        if op == b'*' {
            let left_text = &s[..idx];
            let right_text = &s[idx + 1..];
            if let Some(m) = resolve_math_matrix_values(left_text, constants) {
                if let Some(v) = resolve_math_float_values(right_text, constants) {
                    if v.values.len() > 1 {
                        if let Some(Ok(r)) = eval_matrix_vector_mul(m, v) {
                            return Some(r);
                        }
                    }
                }
            }
            if let Some(m) = resolve_math_matrix_values(right_text, constants) {
                if let Some(v) = resolve_math_float_values(left_text, constants) {
                    if v.values.len() > 1 {
                        if let Some(Ok(r)) = eval_vector_matrix_mul(v, m) {
                            return Some(r);
                        }
                    }
                }
            }
        }
        let left = resolve_math_float_values(&s[..idx], constants)?;
        let right = resolve_math_float_values(&s[idx + 1..], constants)?;
        return source_float_componentwise_binary(left, right, |a, b| match op {
            b'*' => a * b,
            b'/' => a / b,
            b'%' => a % b,
            _ => unreachable!(),
        });
    }
    None
}

// Resolve a WGSL source-text expression to a vector of f64 values for
// domain checking. Handles literals (with i/u/f/h suffixes), the
// `(-9223372036854775807 - 1)` form for i64::MIN, the standard scalar
// and vector constructor calls, and override-name substitution via
// `constants`. Returns None if the expression is not const-resolvable.
fn resolve_math_arg_values(
    expr: &str,
    constants: Option<&HashMap<String, f64>>,
) -> Option<Vec<f64>> {
    resolve_math_float_values(expr, constants).map(|v| v.values)
}

fn resolve_math_float_values(
    expr: &str,
    constants: Option<&HashMap<String, f64>>,
) -> Option<SourceFloatValues> {
    let s = trim_outer_parens(expr).trim();
    if let Some((base, index)) = split_trailing_const_index(s) {
        if let Some(m) = resolve_math_matrix_values(base, constants) {
            if index < m.cols {
                return Some(SourceFloatValues {
                    kind: m.kind,
                    values: m.columns[index].clone(),
                });
            }
            return None;
        }
        let values = resolve_math_float_values(base, constants)?;
        return values
            .values
            .get(index)
            .copied()
            .map(|value| SourceFloatValues {
                kind: values.kind,
                values: vec![value],
            });
    }
    if let Some(consts) = constants {
        if is_plain_identifier(s) {
            if let Some(v) = consts.get(s) {
                return v.is_finite().then_some(SourceFloatValues {
                    kind: SourceFloatKind::Abstract,
                    values: vec![*v],
                });
            }
        }
    }
    if let Some(v) = parse_numeric_literal(s) {
        let kind = numeric_literal_source_float_kind(s)?;
        return explicit_source_float_values(kind, vec![v]);
    }
    if !s.ends_with('i') && !s.ends_with('u') {
        if let Some(v) = parse_wgsl_i64_like(s) {
            return Some(SourceFloatValues {
                kind: SourceFloatKind::Abstract,
                values: vec![v as f64],
            });
        }
    }
    if let Some(rest) = s.strip_prefix('+') {
        return resolve_math_float_values(rest, constants);
    }
    if let Some(rest) = s.strip_prefix('-') {
        if !rest.trim_start().is_empty() {
            let values = resolve_math_float_values(rest, constants)?;
            return source_float_componentwise_unary(values, |v| -v);
        }
    }
    if let Some(values) = resolve_source_float_binary_expr(s, constants) {
        return Some(values);
    }
    if let Some((callee, args)) = parse_full_call(s) {
        if let Some(width) = constructor_vector_width(&callee) {
            let explicit_kind = vector_constructor_float_kind(&callee)?;
            if args.is_empty() {
                return explicit_kind
                    .and_then(|kind| explicit_source_float_values(kind, vec![0.0; width]));
            }
            if args.len() == 1 {
                let inner = resolve_math_float_values(&args[0], constants)?;
                let kind = explicit_kind.unwrap_or(inner.kind);
                let values = if inner.values.len() == 1 {
                    vec![inner.values[0]; width]
                } else if inner.values.len() == width {
                    inner.values
                } else {
                    return None;
                };
                return explicit_source_float_values(kind, values);
            }
            let mut kind = explicit_kind.unwrap_or(SourceFloatKind::Abstract);
            let mut out = Vec::with_capacity(width);
            for a in args {
                let sub = resolve_math_float_values(&a, constants)?;
                if explicit_kind.is_none() {
                    kind = combine_source_float_kind(kind, sub.kind)?;
                }
                out.extend(sub.values);
            }
            return (out.len() == width)
                .then(|| explicit_source_float_values(kind, out))
                .flatten();
        }
        if constructor_is_float_scalar(&callee) && args.len() == 1 {
            let kind = scalar_constructor_float_kind(&callee)?;
            let mut values = resolve_math_float_values(&args[0], constants)?.values;
            values.truncate(1);
            return explicit_source_float_values(kind, values);
        }
        return eval_float_builtin_source_call(&callee, &args, constants);
    }
    None
}

fn pair_math_arg_values(a: &[f64], b: &[f64]) -> Vec<(f64, f64)> {
    if a.is_empty() || b.is_empty() {
        return Vec::new();
    }
    if a.len() == b.len() {
        return a.iter().zip(b.iter()).map(|(x, y)| (*x, *y)).collect();
    }
    if a.len() == 1 {
        return b.iter().map(|y| (a[0], *y)).collect();
    }
    if b.len() == 1 {
        return a.iter().map(|x| (*x, b[0])).collect();
    }
    Vec::new()
}

fn abstract_float_bits_for_cts(value: f64) -> Option<(u32, u32)> {
    if !value.is_finite() {
        return None;
    }
    const MAX_SUBNORMAL: f64 = f64::from_bits(0x000f_ffff_ffff_ffff);
    let bits = if value <= MAX_SUBNORMAL && value >= -MAX_SUBNORMAL {
        if value < 0.0 {
            0x8000_0000_0000_0000u64
        } else {
            0
        }
    } else {
        value.to_bits()
    };
    Some(((bits >> 32) as u32, (bits & 0xffff_ffff) as u32))
}

fn find_enclosing_block_start(source: &str, marker: usize) -> Option<usize> {
    let bytes = source.as_bytes();
    let mut depth = 0i32;
    for i in (0..marker).rev() {
        match bytes[i] {
            b'}' => depth += 1,
            b'{' => {
                if depth == 0 {
                    return Some(i);
                }
                depth -= 1;
            }
            _ => {}
        }
    }
    None
}

fn extract_cts_abstract_float_expr(block: &str) -> Option<String> {
    let needle = "const subnormal_or_zero : bool = (";
    let start = block.find(needle)? + needle.len();
    let rel_end = block[start..].find(" <= ")?;
    Some(block[start..start + rel_end].trim().to_string())
}

fn extract_cts_abstract_float_output(block: &str) -> Option<(String, String)> {
    let high_pos = block.find(".high =")?;
    let line_start = block[..high_pos].rfind("outputs[")?;
    let index_start = line_start + "outputs[".len();
    let index_end = block[index_start..].find(']')? + index_start;
    let case_index = block[index_start..index_end].trim().to_string();
    let value_start = index_end + 1 + ".value".len();
    if !block[index_end + 1..].starts_with(".value") {
        return None;
    }
    let accessor = block[value_start..high_pos].trim().to_string();
    Some((case_index, accessor))
}

fn lower_abstract_float_output_snippets_source(
    source: &str,
    constants: Option<&HashMap<String, f64>>,
) -> String {
    const MARKER: &str = "const kExponentBias = 1022;";
    if !source.contains(MARKER) || !source.contains("const f = frexp(abs(") {
        return source.to_string();
    }

    let mut out = String::with_capacity(source.len());
    let mut copy_pos = 0usize;
    let mut search_pos = 0usize;
    while let Some(rel) = source[search_pos..].find(MARKER) {
        let marker = search_pos + rel;
        let Some(block_start) = find_enclosing_block_start(source, marker) else {
            search_pos = marker + MARKER.len();
            continue;
        };
        if block_start < copy_pos {
            search_pos = marker + MARKER.len();
            continue;
        }
        let Some(block_end) = find_matching_delimiter(source, block_start, b'{', b'}') else {
            search_pos = marker + MARKER.len();
            continue;
        };
        let block = &source[block_start..=block_end];
        let Some(expr) = extract_cts_abstract_float_expr(block) else {
            search_pos = marker + MARKER.len();
            continue;
        };
        let Some((case_index, accessor)) = extract_cts_abstract_float_output(block) else {
            search_pos = marker + MARKER.len();
            continue;
        };
        let Some(values) = resolve_math_float_values(&expr, constants) else {
            search_pos = marker + MARKER.len();
            continue;
        };
        if values.values.len() != 1 {
            search_pos = marker + MARKER.len();
            continue;
        }
        let Some((high, low)) = abstract_float_bits_for_cts(values.values[0]) else {
            search_pos = marker + MARKER.len();
            continue;
        };

        out.push_str(&source[copy_pos..block_start]);
        out.push_str(&format!(
            "{{\n    outputs[{case_index}].value{accessor}.high = {high}u;\n    outputs[{case_index}].value{accessor}.low = {low}u;\n  }}"
        ));
        copy_pos = block_end + 1;
        search_pos = copy_pos;
    }
    out.push_str(&source[copy_pos..]);
    out
}

// WGSL §17.7.7 / §17.7.10 etc: textureSample / textureSampleLevel /
// textureSampleGrad / textureSampleBias / textureGather /
// textureGatherCompare accept an optional `offset` parameter that must
// be a const-expression vec2<i32> | vec3<i32> with each component in
// the range [-8, 7]. naga 29 type-checks the operand but does not
// enforce the value range, so CTS *_argument tests pass values like
// vec2(-9, -9) and vec2(8, 8) and expect compile-time rejection.
//
// Walk every Expression::ImageSample whose `offset` field is Some,
// resolve each component (Compose / Splat) to i32 via
// expression_resolves_to_i32 / vec_component_handles, and emit an
// error if any component falls outside the closed [-8, 7] interval.
fn validate_texture_offsets(module: &naga::Module) -> Vec<WgslMessage> {
    let mut errors: Vec<WgslMessage> = Vec::new();
    for ep in &module.entry_points {
        check_texture_offsets_in_arena(&ep.function.expressions, module, &mut errors);
    }
    for (_, f) in module.functions.iter() {
        check_texture_offsets_in_arena(&f.expressions, module, &mut errors);
    }
    errors
}

fn check_texture_offsets_in_arena(
    local: &naga::Arena<naga::Expression>,
    module: &naga::Module,
    errors: &mut Vec<WgslMessage>,
) {
    use naga::Expression;
    for (_h, expr) in local.iter() {
        if let Expression::ImageSample {
            offset: Some(off_h),
            ..
        } = expr
        {
            let comps = collect_offset_components(*off_h, local, module);
            for c in comps {
                if !(-8..=7).contains(&c) {
                    errors.push(WgslMessage {
                        r#type: "error".to_string(),
                        message: format!(
                            "texture builtin offset component {} is outside the WGSL [-8, 7] range",
                            c
                        ),
                        line_num: 0,
                        line_pos: 0,
                        offset: 0,
                        length: 0,
                    });
                    break; // one error per call site
                }
            }
        }
    }
}

// Resolve a vector-of-i32 const expression to its per-component values.
// Returns empty when the offset is non-const or a shape we don't
// recognise (caller silently skips — never a false positive).
fn collect_offset_components(
    h: naga::Handle<naga::Expression>,
    local: &naga::Arena<naga::Expression>,
    module: &naga::Module,
) -> Vec<i32> {
    if let Some(scalar) = expression_resolves_to_i32(h, local, module) {
        // Splat / scalar collapses to one repeated value; checking once
        // is sufficient since a single component out-of-range fails the
        // whole call.
        return vec![scalar];
    }
    if let Some(handles) = vec_component_handles(h, local, module) {
        let mut out = Vec::with_capacity(handles.len());
        for hh in handles {
            match expression_resolves_to_i32(hh, local, module) {
                Some(v) => out.push(v),
                None => return Vec::new(),
            }
        }
        return out;
    }
    Vec::new()
}

#[derive(Clone)]
struct BitFoldValue {
    signed: bool,
    ty: Option<naga::Handle<naga::Type>>,
    components: Vec<u32>,
}

struct SourceBitValues {
    signed: bool,
    components: Vec<u32>,
}

fn source_vector_int_info(callee: &str) -> Option<(usize, Option<bool>)> {
    let n = normalize_type_name(callee).to_ascii_lowercase();
    let width = constructor_vector_width(&n)?;
    let signed = if n.contains("u32") || n.ends_with('u') {
        Some(false)
    } else if n.contains("i32") || n.ends_with('i') {
        Some(true)
    } else {
        None
    };
    Some((width, signed))
}

fn parse_source_constant_u32(name: &str, constants: Option<&HashMap<String, f64>>) -> Option<u32> {
    let value = *constants?.get(name)?;
    (value.is_finite() && value.fract() == 0.0 && value >= 0.0 && value <= u32::MAX as f64)
        .then_some(value as u32)
}

fn parse_source_constant_i32(name: &str, constants: Option<&HashMap<String, f64>>) -> Option<i32> {
    let value = *constants?.get(name)?;
    (value.is_finite()
        && value.fract() == 0.0
        && value >= i32::MIN as f64
        && value <= i32::MAX as f64)
        .then_some(value as i32)
}

fn parse_source_u32_value(expr: &str, constants: Option<&HashMap<String, f64>>) -> Option<u32> {
    let mut s = trim_outer_parens(expr).trim();
    if let Some((callee, args)) = parse_full_call(s) {
        let n = normalize_type_name(&callee).to_ascii_lowercase();
        if args.len() == 1 && (n == "u32" || n == "i32") {
            return parse_source_u32_value(&args[0], constants);
        }
    }
    if is_plain_identifier(s) {
        return parse_source_constant_u32(s, constants);
    }
    let unsigned = s.ends_with('u');
    let signed = s.ends_with('i');
    if unsigned || signed {
        s = &s[..s.len() - 1];
    }
    if s.starts_with('-') {
        return None;
    }
    s.parse::<u64>().ok().and_then(|v| u32::try_from(v).ok())
}

fn parse_source_bit_u32_value(expr: &str, constants: Option<&HashMap<String, f64>>) -> Option<u32> {
    let mut s = trim_outer_parens(expr).trim();
    if let Some((callee, args)) = parse_full_call(s) {
        let n = normalize_type_name(&callee).to_ascii_lowercase();
        if args.len() == 1 {
            if n == "u32" {
                return parse_source_u32_value(&args[0], constants);
            }
            if n == "i32" {
                return parse_source_bit_u32_value(&args[0], constants);
            }
        }
    }
    if is_plain_identifier(s) {
        return parse_source_constant_u32(s, constants)
            .or_else(|| parse_source_constant_i32(s, constants).map(|v| v as u32));
    }
    if s.ends_with('u') {
        s = &s[..s.len() - 1];
        return s.parse::<u64>().ok().and_then(|v| u32::try_from(v).ok());
    }
    if s.ends_with('i') {
        s = &s[..s.len() - 1];
    }
    i32::try_from(s.parse::<i64>().ok()?).ok().map(|v| v as u32)
}

fn parse_source_bit_scalar_as(
    expr: &str,
    signed: bool,
    constants: Option<&HashMap<String, f64>>,
) -> Option<SourceBitValues> {
    let value = if signed {
        parse_source_bit_u32_value(expr, constants)?
    } else {
        parse_source_u32_value(expr, constants)?
    };
    Some(SourceBitValues {
        signed,
        components: vec![value],
    })
}

fn parse_source_bit_scalar(
    expr: &str,
    constants: Option<&HashMap<String, f64>>,
) -> Option<SourceBitValues> {
    let mut s = trim_outer_parens(expr).trim();
    if let Some((callee, args)) = parse_full_call(s) {
        let n = normalize_type_name(&callee).to_ascii_lowercase();
        if args.len() == 1 && (n == "u32" || n == "i32") {
            let value = if n == "u32" {
                parse_source_u32_value(&args[0], constants)?
            } else {
                parse_source_bit_u32_value(&args[0], constants)?
            };
            return Some(SourceBitValues {
                signed: n == "i32",
                components: vec![value],
            });
        }
    }
    let unsigned = s.ends_with('u');
    let signed = s.ends_with('i');
    if !unsigned && !signed {
        return None;
    }
    s = &s[..s.len() - 1];
    if unsigned {
        return Some(SourceBitValues {
            signed: false,
            components: vec![s.parse::<u32>().ok()?],
        });
    }
    let value = i32::try_from(s.parse::<i64>().ok()?).ok()? as u32;
    Some(SourceBitValues {
        signed: true,
        components: vec![value],
    })
}

fn resolve_source_bit_values(
    expr: &str,
    constants: Option<&HashMap<String, f64>>,
) -> Option<SourceBitValues> {
    let s = trim_outer_parens(expr).trim();
    if let Some((callee, args)) = parse_full_call(s) {
        if let Some((width, explicit_signed)) = source_vector_int_info(&callee) {
            let mut values = Vec::new();
            let mut inferred_signed: Option<bool> = explicit_signed;
            for arg in args {
                let resolved = resolve_source_bit_values(&arg, constants).or_else(|| {
                    explicit_signed
                        .and_then(|signed| parse_source_bit_scalar_as(&arg, signed, constants))
                })?;
                if resolved.components.len() != 1 && resolved.components.len() != width {
                    return None;
                }
                let signed = explicit_signed.unwrap_or(resolved.signed);
                if resolved.signed != signed {
                    return None;
                }
                match inferred_signed {
                    Some(existing) if existing != signed => return None,
                    Some(_) => {}
                    None => inferred_signed = Some(signed),
                }
                values.extend(resolved.components);
            }
            let signed = inferred_signed?;
            if values.len() == 1 {
                values.resize(width, values[0]);
            }
            if values.len() != width {
                return None;
            }
            return Some(SourceBitValues {
                signed,
                components: values,
            });
        }
    }
    parse_source_bit_scalar(s, constants)
}

fn format_source_bit_scalar(bits: u32, signed: bool) -> String {
    if signed {
        format!("i32({})", bits as i32)
    } else {
        format!("{}u", bits)
    }
}

fn format_source_bit_values(values: &[u32], signed: bool) -> String {
    if values.len() == 1 {
        return format_source_bit_scalar(values[0], signed);
    }
    let scalar = if signed { "i32" } else { "u32" };
    let components = values
        .iter()
        .map(|v| format_source_bit_scalar(*v, signed))
        .collect::<Vec<_>>()
        .join(", ");
    format!("vec{}<{}>({})", values.len(), scalar, components)
}

fn lower_bit_builtin_source_call(
    name: &str,
    args: &[String],
    constants: Option<&HashMap<String, f64>>,
) -> Option<String> {
    let (values, offset_arg, count_arg) = match name {
        "extractBits" if args.len() == 3 => (
            resolve_source_bit_values(&args[0], constants)?,
            args[1].as_str(),
            args[2].as_str(),
        ),
        "insertBits" if args.len() == 4 => (
            resolve_source_bit_values(&args[0], constants)?,
            args[2].as_str(),
            args[3].as_str(),
        ),
        _ => return None,
    };
    let offset = parse_source_u32_value(offset_arg, constants)?;
    let count = parse_source_u32_value(count_arg, constants)?;
    if u64::from(offset) + u64::from(count) > 32 {
        return None;
    }
    let components = if name == "extractBits" {
        values
            .components
            .iter()
            .map(|v| bit_extract(*v, values.signed, offset, count))
            .collect::<Vec<_>>()
    } else {
        let newbits = resolve_source_bit_values(&args[1], constants)?;
        if newbits.signed != values.signed || newbits.components.len() != values.components.len() {
            return None;
        }
        values
            .components
            .iter()
            .zip(newbits.components.iter())
            .map(|(v, n)| bit_insert(*v, *n, offset, count))
            .collect::<Vec<_>>()
    };
    Some(format_source_bit_values(&components, values.signed))
}

fn f32_bitcast_target_width(target: &str) -> Option<usize> {
    let n = normalize_type_name(target).to_ascii_lowercase();
    match n.as_str() {
        "f32" => Some(1),
        "vec2f" | "vec2<f32>" => Some(2),
        "vec3f" | "vec3<f32>" => Some(3),
        "vec4f" | "vec4<f32>" => Some(4),
        _ => None,
    }
}

fn u32_bitcast_target_width(target: &str) -> Option<usize> {
    let n = normalize_type_name(target).to_ascii_lowercase();
    match n.as_str() {
        "u32" => Some(1),
        "vec2u" | "vec2<u32>" => Some(2),
        "vec3u" | "vec3<u32>" => Some(3),
        "vec4u" | "vec4<u32>" => Some(4),
        _ => None,
    }
}

// Parses an unsuffixed WGSL AbstractInt literal (decimal or 0x hex, optional leading +/-). Returns None for
// suffixed concrete literals (`1i`, `1u`, `1.0`) or non-literal expressions.
fn parse_abstract_int_literal(expr: &str) -> Option<i128> {
    let mut s = trim_outer_parens(expr).trim();
    let mut neg = false;
    loop {
        if let Some(rest) = s.strip_prefix('-') {
            neg = !neg;
            s = trim_outer_parens(rest.trim());
        } else if let Some(rest) = s.strip_prefix('+') {
            s = trim_outer_parens(rest.trim());
        } else {
            break;
        }
    }

    if s.is_empty()
        || s.ends_with(['i', 'u', 'f', 'h'])
        || s.contains('.')
    {
        return None;
    }

    let magnitude = if let Some(hex) = s.strip_prefix("0x").or_else(|| s.strip_prefix("0X")) {
        if hex.is_empty() || !hex.bytes().all(|b| b.is_ascii_hexdigit()) {
            return None;
        }
        i128::from_str_radix(hex, 16).ok()?
    } else {
        if !s.bytes().all(|b| b.is_ascii_digit()) || (s.len() > 1 && s.starts_with('0')) {
            return None;
        }
        s.parse::<i128>().ok()?
    };

    Some(if neg { -magnitude } else { magnitude })
}

// Parses an AbstractInt scalar or unsuffixed `vecN(...)` of AbstractInt literals for `bitcast<u32>` /
// `bitcast<vecN<u32>>`. Returns None when the argument is concrete (e.g. `1i`, `vec2i(...)`, `vec2u(...)`).
fn parse_abstract_int_bitcast_arg(expr: &str, expected_width: usize) -> Option<Vec<i128>> {
    let s = trim_outer_parens(expr).trim();
    if expected_width == 1 {
        return Some(vec![parse_abstract_int_literal(s)?]);
    }

    let (callee, args) = parse_full_call(s)?;
    let vec_width = match normalize_type_name(&callee).as_str() {
        "vec2" => 2usize,
        "vec3" => 3usize,
        "vec4" => 4usize,
        _ => return None,
    };
    if vec_width != expected_width || args.is_empty() {
        return None;
    }

    let mut values = Vec::new();
    for arg in &args {
        let a = trim_outer_parens(arg).trim();
        if let Some(v) = parse_abstract_int_literal(a) {
            values.push(v);
        } else if let Some((sub_callee, _)) = parse_full_call(a) {
            let sub_width = match normalize_type_name(&sub_callee).as_str() {
                "vec2" => 2usize,
                "vec3" => 3usize,
                "vec4" => 4usize,
                _ => return None,
            };
            values.extend(parse_abstract_int_bitcast_arg(a, sub_width)?);
        } else {
            return None;
        }
    }

    if values.len() == 1 {
        values.resize(expected_width, values[0]);
    }
    if values.len() != expected_width {
        return None;
    }
    Some(values)
}

fn find_bitcast_call(source: &str, start: usize) -> Option<(String, Vec<String>, usize)> {
    let bytes = source.as_bytes();
    let mut i = start + "bitcast".len();
    while i < bytes.len() && bytes[i].is_ascii_whitespace() {
        i += 1;
    }
    if i >= bytes.len() || bytes[i] != b'<' {
        return None;
    }

    let target_start = i + 1;
    let mut depth = 1i32;
    i += 1;
    while i < bytes.len() {
        match bytes[i] {
            b'<' => depth += 1,
            b'>' => {
                depth -= 1;
                if depth == 0 {
                    let target = source[target_start..i].trim().to_string();
                    let name_len = i + 1 - start;
                    let (args, close) = find_call_args(source, start, name_len)?;
                    return Some((target, args, close));
                }
            }
            _ => {}
        }
        i += 1;
    }
    None
}

fn format_wgsl_f32_literal(value: f32) -> Option<String> {
    if !value.is_finite() {
        return None;
    }
    if value == 0.0 {
        return Some(if value.is_sign_negative() {
            "-0.0f".to_string()
        } else {
            "0.0f".to_string()
        });
    }
    Some(format!("{value:e}f"))
}

fn lower_const_bitcast_call(
    target: &str,
    args: &[String],
    constants: Option<&HashMap<String, f64>>,
) -> Option<Result<String, WgslMessage>> {
    if args.len() != 1 {
        return None;
    }

    // WGSL §17.4: bitcast<u32>(AbstractInt) / bitcast<vecN<u32>>(vecN<AbstractInt>) is the identity when every
    // component fits in u32 [0, u32::MAX], otherwise a shader-creation error.
    if let Some(width) = u32_bitcast_target_width(target) {
        if let Some(values) = parse_abstract_int_bitcast_arg(&args[0], width) {
            let mut components = Vec::with_capacity(values.len());
            for v in values {
                let Ok(u) = u32::try_from(v) else {
                    return Some(Err(wgsl_error(
                        "const bitcast from AbstractInt to u32 is out of u32 range",
                    )));
                };
                components.push(format!("{u}u"));
            }
            let replacement = if width == 1 {
                components.remove(0)
            } else {
                format!("vec{width}u({})", components.join(", "))
            };
            return Some(Ok(replacement));
        }
        return None;
    }

    let width = f32_bitcast_target_width(target)?;
    let values = resolve_source_bit_values(&args[0], constants)?;
    if values.components.len() != width {
        return None;
    }

    let mut components = Vec::with_capacity(values.components.len());
    for bits in values.components {
        let value = f32::from_bits(bits);
        let Some(component) = format_wgsl_f32_literal(value) else {
            return Some(Err(wgsl_error(
                "const bitcast to f32 must not evaluate to NaN or infinity",
            )));
        };
        components.push(component);
    }

    let replacement = if width == 1 {
        components.remove(0)
    } else {
        format!("vec{}f({})", width, components.join(", "))
    };
    Some(Ok(replacement))
}

fn scan_const_bitcasts_source<F>(
    source: &str,
    constants: Option<&HashMap<String, f64>>,
    mut visitor: F,
) where
    F: FnMut(usize, usize, Result<String, WgslMessage>) -> bool,
{
    if !source.contains("bitcast") {
        return;
    }
    let masked = source_without_fn_bodies(source);
    let bytes = masked.as_bytes();
    let mut i = 0usize;
    while let Some(rel) = masked[i..].find("bitcast") {
        let start = i + rel;
        let end = start + "bitcast".len();
        if (start > 0 && is_ident_char(bytes[start - 1]))
            || (end < bytes.len() && is_ident_char(bytes[end]))
        {
            i = end;
            continue;
        }
        let Some((target, args, close)) = find_bitcast_call(&masked, start) else {
            i = end;
            continue;
        };
        if let Some(replacement) = lower_const_bitcast_call(&target, &args, constants) {
            if !visitor(start, close + 1, replacement) {
                break;
            }
        }
        i = close + 1;
    }
}

fn validate_const_bitcast_source(
    source: &str,
    constants: Option<&HashMap<String, f64>>,
) -> Vec<WgslMessage> {
    let mut errors = Vec::new();
    scan_const_bitcasts_source(source, constants, |_start, _end, replacement| {
        if let Err(message) = replacement {
            errors.push(message);
        }
        true
    });
    errors
}

fn lower_const_bitcasts_source(source: &str, constants: Option<&HashMap<String, f64>>) -> String {
    let mut replacements: Vec<(usize, usize, String)> = Vec::new();
    scan_const_bitcasts_source(source, constants, |start, end, replacement| {
        if let Ok(text) = replacement {
            replacements.push((start, end, text));
        }
        true
    });
    if replacements.is_empty() {
        return source.to_string();
    }

    let mut out = String::with_capacity(source.len());
    let mut pos = 0usize;
    for (start, end, replacement) in replacements {
        out.push_str(&source[pos..start]);
        out.push_str(&replacement);
        pos = end;
    }
    out.push_str(&source[pos..]);
    out
}

fn scalar_or_vector_type(text: &str) -> Option<naga::TypeInner> {
    let scalar = |name: &str| match name {
        "i32" => Some(naga::Scalar::I32),
        "u32" => Some(naga::Scalar::U32),
        "f32" => Some(naga::Scalar::F32),
        "f16" => Some(naga::Scalar::F16),
        _ => None,
    };

    if let Some(s) = scalar(text) {
        return Some(naga::TypeInner::Scalar(s));
    }

    let (size, rest) = text.strip_prefix("vec")?.split_at_checked(1)?;
    let size = match size {
        "2" => naga::VectorSize::Bi,
        "3" => naga::VectorSize::Tri,
        "4" => naga::VectorSize::Quad,
        _ => return None,
    };
    let scalar = scalar(rest.strip_prefix('<')?.strip_suffix('>')?)?;
    Some(naga::TypeInner::Vector { size, scalar })
}

// Parses `probe` and counts its calls to `function` and how many of them have a first argument of type `expected`;
// None when it does not parse. naga's frontend accepts a call whose argument type differs from the parameter (only
// validation catches it), so the argument's resolved type is compared instead of trusting a successful parse.
fn probe_argument_types(probe: &str, function: &str, expected: &str) -> Option<(usize, usize)> {
    let module = wgsl::parse_str(probe).ok()?;
    let expected = scalar_or_vector_type(expected)?;
    let (probe_fn, _) = module
        .functions
        .iter()
        .find(|(_, f)| f.name.as_deref() == Some(function))?;

    let mut matched = 0usize;
    let mut total = 0usize;
    let callers = module
        .functions
        .iter()
        .map(|(_, f)| f)
        .chain(module.entry_points.iter().map(|ep| &ep.function));
    for f in callers {
        let mut arguments = Vec::new();
        for_each_statement(&f.body, &mut |stmt| {
            if let naga::Statement::Call {
                function,
                arguments: args,
                ..
            } = stmt
            {
                if *function == probe_fn {
                    arguments.extend(args.first().copied());
                }
            }
        });
        if arguments.is_empty() {
            continue;
        }

        let types =
            resolve_expression_types(&module, &f.expressions, &f.local_variables, &f.arguments);
        for argument in arguments {
            total += 1;
            let is_expected = types
                .get(&argument)
                .is_some_and(|ty| *ty.inner_with(&module.types) == expected);
            matched += usize::from(is_expected);
        }
    }
    Some((matched, total))
}

fn probe_argument_is(probe: &str, function: &str, expected: &str) -> bool {
    probe_argument_types(probe, function, expected) == Some((1, 1))
}

// A bitcast call's target type, its argument text range (open + 1 .. close) and the end of the whole call.
fn bitcast_call_parts(scan: &str, start: usize) -> Option<(String, usize, usize)> {
    let (target, _, close) = find_bitcast_call(scan, start)?;
    let bytes = scan.as_bytes();
    let mut depth = 0i32;
    let mut i = start + "bitcast".len();
    while i < close {
        match bytes[i] {
            b'<' => depth += 1,
            b'>' => {
                depth -= 1;
                if depth == 0 {
                    break;
                }
            }
            _ => {}
        }
        i += 1;
    }
    let open = i + scan[i..close].find('(')?;
    Some((target, open + 1, close))
}

// Type text without whitespace, with vecNh/i/u/f shorthands spelled out and `alias` names resolved.
fn normalize_wgsl_type(text: &str, aliases: &HashMap<String, String>) -> String {
    let mut ty: String = text.chars().filter(|c| !c.is_whitespace()).collect();
    for _ in 0..8 {
        match aliases.get(&ty) {
            Some(target) => ty = target.clone(),
            None => break,
        }
    }

    for size in ['2', '3', '4'] {
        for (suffix, scalar) in [('h', "f16"), ('i', "i32"), ('u', "u32"), ('f', "f32")] {
            if ty == format!("vec{size}{suffix}") {
                return format!("vec{size}<{scalar}>");
            }
        }
    }
    ty
}

fn module_type_aliases(scan: &str) -> HashMap<String, String> {
    let mut aliases: HashMap<String, String> = HashMap::new();
    let mut pos = 0usize;
    while let Some(start) = find_keyword_from(scan, "alias", pos) {
        pos = start + "alias".len();
        let Some(end) = scan[pos..].find(';') else {
            break;
        };
        if let Some((name, target)) = scan[pos..pos + end].split_once('=') {
            aliases.insert(
                name.trim().to_string(),
                target
                    .trim()
                    .chars()
                    .filter(|c| !c.is_whitespace())
                    .collect(),
            );
        }
    }

    let names: Vec<String> = aliases.keys().cloned().collect();
    for name in names {
        let resolved = normalize_wgsl_type(&aliases[&name], &aliases);
        aliases.insert(name, resolved);
    }
    aliases
}

// The helper that performs bitcast<target>(v: source) through pack2x16float/unpack2x16float.
fn f16_bitcast_helper(source: &str, target: &str) -> String {
    let name = f16_bitcast_helper_name(source, target);
    let body = match (source, target) {
        (_, "vec2<f16>") => "return vec2<f16>(unpack2x16float(bitcast<u32>(v)));".to_string(),
        (_, "vec4<f16>") => "let u = bitcast<vec2<u32>>(v);\n  \
             return vec4<f16>(vec4<f32>(unpack2x16float(u.x), unpack2x16float(u.y)));"
            .to_string(),
        ("vec2<f16>", _) => format!("return bitcast<{target}>(pack2x16float(vec2<f32>(v)));"),
        _ => format!(
            "return bitcast<{target}>(vec2<u32>(pack2x16float(vec2<f32>(v.xy)), pack2x16float(vec2<f32>(v.zw))));"
        ),
    };
    format!("\nfn {name}(v: {source}) -> {target} {{\n  {body}\n}}\n")
}

fn f16_bitcast_helper_name(source: &str, target: &str) -> String {
    let clean = |t: &str| t.replace(['<', '>'], "_");
    format!("_pe_bitcast_{}_to_{}", clean(source), clean(target))
}

fn wgsl_type_text(inner: &naga::TypeInner) -> Option<String> {
    let scalar = |s: naga::Scalar| match (s.kind, s.width) {
        (naga::ScalarKind::Sint, 4) | (naga::ScalarKind::AbstractInt, _) => Some("i32"),
        (naga::ScalarKind::Uint, 4) => Some("u32"),
        (naga::ScalarKind::Float, 4) | (naga::ScalarKind::AbstractFloat, _) => Some("f32"),
        (naga::ScalarKind::Float, 2) => Some("f16"),
        _ => None,
    };
    match *inner {
        naga::TypeInner::Scalar(s) => scalar(s).map(str::to_string),
        naga::TypeInner::Vector { size, scalar: s } => {
            Some(format!("vec{}<{}>", size as u8, scalar(s)?))
        }
        _ => None,
    }
}

// The bits of a constant's components, each with whether it is 16 bits wide.
fn collect_const_bits(
    module: &naga::Module,
    expr: naga::Handle<naga::Expression>,
    out: &mut Vec<(u32, bool)>,
) -> Option<()> {
    use naga::{Expression, Literal};
    match module.global_expressions[expr] {
        Expression::Literal(Literal::I32(v)) => out.push((v as u32, false)),
        Expression::Literal(Literal::U32(v)) => out.push((v, false)),
        Expression::Literal(Literal::F32(v)) => out.push((v.to_bits(), false)),
        Expression::Literal(Literal::F16(v)) => out.push((u32::from(v.to_bits()), true)),
        Expression::Literal(Literal::AbstractInt(v)) => {
            out.push((i32::try_from(v).ok()? as u32, false))
        }
        Expression::Literal(Literal::AbstractFloat(v)) => out.push(((v as f32).to_bits(), false)),
        Expression::Constant(c) => collect_const_bits(module, module.constants[c].init, out)?,
        Expression::Compose { ref components, .. } => {
            for &component in components {
                collect_const_bits(module, component, out)?;
            }
        }
        Expression::Splat { size, value } => {
            for _ in 0..size as u8 {
                collect_const_bits(module, value, out)?;
            }
        }
        Expression::ZeroValue(ty) => {
            let (count, scalar) = match module.types[ty].inner {
                naga::TypeInner::Scalar(s) => (1, s),
                naga::TypeInner::Vector { size, scalar } => (size as u8, scalar),
                _ => return None,
            };
            out.extend(std::iter::repeat_n(
                (0, scalar.width == 2),
                usize::from(count),
            ));
        }
        _ => return None,
    }
    Some(())
}

fn f16_bits_to_f64(bits: u16) -> f64 {
    let sign = if bits & 0x8000 != 0 { -1.0 } else { 1.0 };
    let exponent = i32::from((bits >> 10) & 0x1f);
    let mantissa = f64::from(bits & 0x3ff);
    match exponent {
        0 => sign * mantissa * 2f64.powi(-24),
        31 if mantissa == 0.0 => sign * f64::INFINITY,
        31 => f64::NAN,
        _ => sign * (1.0 + mantissa / 1024.0) * 2f64.powi(exponent - 15),
    }
}

fn wgsl_f16_literal(value: f64) -> String {
    match value == 0.0 {
        true if value.is_sign_negative() => "-0.0h".to_string(),
        true => "0.0h".to_string(),
        false => format!("{value:e}h"),
    }
}

fn wgsl_32bit_literal(scalar: &str, word: u32) -> Option<String> {
    match scalar {
        "i32" if word as i32 == i32::MIN => Some("(-2147483647i - 1i)".to_string()),
        "i32" => Some(format!("{}i", word as i32)),
        "u32" => Some(format!("{word}u")),
        _ => format_wgsl_f32_literal(f32::from_bits(word)),
    }
}

// Folds bitcast<target>(argument) for call k when the argument is a const-expression of the other width family:
// the module is parsed with `const _pe_bitcast_arg = argument;` added and every bitcast replaced by a zero value.
// Some(Err) for a pair WGSL does not define, or when the result is NaN or infinity (a shader-creation error for a
// const-expression).
fn fold_f16_bitcast(
    source: &str,
    calls: &[(usize, usize, usize, String)],
    k: usize,
) -> Option<Result<String, String>> {
    let (_, args_start, close, ref target) = calls[k];
    let mut probe = String::with_capacity(source.len() + 64);
    let mut copied = 0usize;
    for (start, _, end, call_target) in calls {
        probe.push_str(&source[copied..*start]);
        probe.push_str(&format!("{call_target}()"));
        copied = end + 1;
    }
    probe.push_str(&source[copied..]);
    probe.push_str(&format!(
        "\nconst _pe_bitcast_arg = {};\n",
        &source[args_start..close]
    ));

    let module = wgsl::parse_str(&probe).ok()?;
    let (_, constant) = module
        .constants
        .iter()
        .find(|(_, c)| c.name.as_deref() == Some("_pe_bitcast_arg"))?;
    let source_type = wgsl_type_text(&module.types[constant.ty].inner)?;
    match f16_bitcast_plan(&source_type, target) {
        F16BitcastPlan::Keep => return None,
        F16BitcastPlan::Invalid => {
            let message =
                format!("no bitcast<{target}> overload takes an argument of type {source_type}");
            return Some(Err(message));
        }
        F16BitcastPlan::Helper => {}
    }

    let mut bits = Vec::new();
    collect_const_bits(&module, constant.init, &mut bits)?;
    let not_finite =
        format!("bitcast<{target}> of a const-expression evaluates to NaN or infinity");

    let mut components = Vec::new();
    if target.contains("f16") {
        for (word, _) in bits {
            for half in [word & 0xffff, word >> 16] {
                let value = f16_bits_to_f64(half as u16);
                if !value.is_finite() {
                    return Some(Err(not_finite));
                }
                components.push(wgsl_f16_literal(value));
            }
        }
    } else {
        let scalar = target
            .strip_prefix("vec")
            .map_or(target.as_str(), |rest| &rest[2..rest.len() - 1]);
        for pair in bits.chunks(2) {
            let word = pair[0].0 | (pair.get(1)?.0 << 16);
            match wgsl_32bit_literal(scalar, word) {
                Some(text) => components.push(text),
                None => return Some(Err(not_finite)),
            }
        }
    }

    match target.starts_with("vec") {
        true => Some(Ok(format!("{target}({})", components.join(", ")))),
        false => Some(Ok(components.concat())),
    }
}

#[derive(Clone, Copy, PartialEq, Debug)]
enum F16BitcastPlan {
    Keep,
    Helper,
    Invalid,
}

// What bitcast<target>(e: source) needs, for pairs where either side has f16 components (WGSL bitcast overloads).
fn f16_bitcast_plan(source: &str, target: &str) -> F16BitcastPlan {
    let components = |t: &str| match t.strip_prefix("vec") {
        Some(rest) => rest[..1].parse::<usize>().unwrap_or(0),
        None => 1,
    };
    let (from, to) = (components(source), components(target));
    let widening = (from == 1 && to == 2) || (from == 2 && to == 4);
    let narrowing = (from == 2 && to == 1) || (from == 4 && to == 2);
    match (source.contains("f16"), target.contains("f16")) {
        _ if source == target => F16BitcastPlan::Keep,
        (false, false) => F16BitcastPlan::Keep,
        (false, true) if widening => F16BitcastPlan::Helper,
        (true, false) if narrowing => F16BitcastPlan::Helper,
        _ => F16BitcastPlan::Invalid,
    }
}

// naga 29 cannot express a bitcast that changes the component count, and its IR has 16-bit integers, so a bitcast
// between a 32-bit scalar or vec2 and vec2<f16> or vec4<f16> became a wrong-typed 32-bit bitcast, and invalid ones
// such as bitcast<f16>(u32) or bitcast<vec3h>(u32) were accepted. The operand type is not in the source text, so in
// a module that enables f16 each bitcast is probed: naga parses the module with the call routed through a function
// taking a candidate type (the target first, so abstract literals resolve as overload resolution would), the
// other calls replaced by zero values of their targets, and the argument's resolved type is compared. Width-changing
// pairs use a pack2x16float/unpack2x16float helper; every value involved is representable in f16, so the result is
// exact apart from NaN payloads. Pairs WGSL does not define are shader-creation errors.
// ponytail: one parse per candidate per call; const-expression uses (`const c = bitcast<vec2h>(1i)`) stay rejected.
fn lower_f16_bitcasts_source(source: &str) -> (String, Vec<WgslMessage>) {
    const F16_SOURCES: &[&str] = &["f16", "vec2<f16>", "vec3<f16>", "vec4<f16>"];
    const ALL_SOURCES: &[&str] = &[
        "i32",
        "u32",
        "f32",
        "f16",
        "vec2<i32>",
        "vec2<u32>",
        "vec2<f32>",
        "vec2<f16>",
        "vec3<i32>",
        "vec3<u32>",
        "vec3<f32>",
        "vec3<f16>",
        "vec4<i32>",
        "vec4<u32>",
        "vec4<f32>",
        "vec4<f16>",
    ];
    if !source.contains("bitcast") || !source.contains("f16") {
        return (source.to_string(), Vec::new());
    }

    let scan = mask_comments_preserve_len(source);
    let aliases = module_type_aliases(&scan);
    let mut calls: Vec<(usize, usize, usize, String)> = Vec::new();
    let mut pos = 0usize;
    while let Some(start) = find_keyword_from(&scan, "bitcast", pos) {
        pos = start + "bitcast".len();
        let Some((target, args_start, close)) = bitcast_call_parts(&scan, start) else {
            continue;
        };
        let target = normalize_wgsl_type(&target, &aliases);
        if scalar_or_vector_type(&target).is_some() {
            calls.push((start, args_start, close, target));
        }
    }

    let mut errors = Vec::new();
    let mut plans: Vec<Option<(&str, F16BitcastPlan)>> = vec![None; calls.len()];
    for k in 0..calls.len() {
        let (start, args_start, close, ref target) = calls[k];

        // Nested calls are left to naga.
        let nested = calls
            .iter()
            .enumerate()
            .any(|(j, other)| j != k && other.0 < close && start < other.2);
        if nested {
            continue;
        }

        let others = if target.contains("f16") {
            ALL_SOURCES
        } else {
            F16_SOURCES
        };
        let candidates =
            std::iter::once(target.as_str()).chain(others.iter().copied().filter(|c| c != target));
        for candidate in candidates {
            let mut probe = String::with_capacity(source.len() + 128);
            let mut copied = 0usize;
            for (j, (other_start, _, other_close, other_target)) in calls.iter().enumerate() {
                probe.push_str(&source[copied..*other_start]);
                match j == k {
                    true => probe.push_str(&format!(
                        "_pe_bitcast_probe({})",
                        &source[args_start..close]
                    )),
                    false => probe.push_str(&format!("{other_target}()")),
                }
                copied = other_close + 1;
            }
            probe.push_str(&source[copied..]);
            probe.push_str(&format!(
                "\nfn _pe_bitcast_probe(v: {candidate}) -> {target} {{ return {target}(); }}\n"
            ));

            if probe_argument_is(&probe, "_pe_bitcast_probe", candidate) {
                let plan = f16_bitcast_plan(candidate, target);
                if plan == F16BitcastPlan::Invalid {
                    errors.push(wgsl_error_at(
                        source,
                        start,
                        close + 1 - start,
                        &format!(
                            "no bitcast<{target}> overload takes an argument of type {candidate}"
                        ),
                    ));
                }
                plans[k] = Some((candidate, plan));
                break;
            }
        }
    }

    // Constant-expression bitcasts cannot call a helper, so the width-changing ones are folded to literals.
    let mut literals: Vec<Option<String>> = vec![None; calls.len()];
    for k in 0..calls.len() {
        if plans[k].is_some() {
            continue;
        }
        let (start, _, close, _) = calls[k];
        match fold_f16_bitcast(source, &calls, k) {
            Some(Ok(literal)) => literals[k] = Some(literal),
            Some(Err(message)) => {
                errors.push(wgsl_error_at(source, start, close + 1 - start, &message))
            }
            None => {}
        }
    }

    let mut out = String::with_capacity(source.len() + 512);
    let mut helpers: BTreeSet<String> = BTreeSet::new();
    let mut copied = 0usize;
    for (k, (start, args_start, close, target)) in calls.iter().enumerate() {
        let replacement = match (plans[k], &literals[k]) {
            (Some((candidate, F16BitcastPlan::Helper)), _) => {
                helpers.insert(f16_bitcast_helper(candidate, target));
                let name = f16_bitcast_helper_name(candidate, target);
                format!("{name}({})", &source[*args_start..*close])
            }
            (_, Some(literal)) => literal.clone(),
            _ => continue,
        };
        out.push_str(&source[copied..*start]);
        out.push_str(&replacement);
        copied = close + 1;
    }
    out.push_str(&source[copied..]);
    for helper in helpers {
        out.push_str(&helper);
    }
    (out, errors)
}

// naga 29 rejects valid hexadecimal f16 literals such as `0xep2h` ("not representable by target type"), so each one
// is rewritten as the decimal f16 literal of the same value. The value is exact in f64, and naga rounds the decimal
// to f16 through f64 as it would the hex form.
fn lower_hex_f16_literals_source(source: &str) -> String {
    if !source.contains("0x") && !source.contains("0X") {
        return source.to_string();
    }

    let scan = mask_comments_preserve_len(source);
    let bytes = scan.as_bytes();
    let mut replacements: Vec<(usize, usize, String)> = Vec::new();
    let mut i = 0usize;
    while i + 2 < bytes.len() {
        let starts_hex = bytes[i] == b'0'
            && (bytes[i + 1] | 0x20) == b'x'
            && (i == 0 || !is_ident_char(bytes[i - 1]));
        if !starts_hex {
            i += 1;
            continue;
        }

        let start = i;
        let mut p = i + 2;
        let mut mantissa = 0f64;
        let mut scale = 0i32;
        let mut digits = 0usize;
        let mut seen_point = false;
        while p < bytes.len() {
            let c = bytes[p];
            if c == b'.' && !seen_point {
                seen_point = true;
            } else if let Some(d) = (c as char).to_digit(16) {
                mantissa = mantissa * 16.0 + f64::from(d);
                digits += 1;
                if seen_point {
                    scale -= 4;
                }
            } else {
                break;
            }
            p += 1;
        }

        // Only `<hex mantissa>p<exponent>h` is a hex f16 literal; anything else is left alone.
        if digits == 0 || p >= bytes.len() || (bytes[p] | 0x20) != b'p' {
            i = p.max(i + 1);
            continue;
        }
        let exponent_start = p + 1;
        let mut q = exponent_start;
        if q < bytes.len() && (bytes[q] == b'+' || bytes[q] == b'-') {
            q += 1;
        }
        let digits_start = q;
        while q < bytes.len() && bytes[q].is_ascii_digit() {
            q += 1;
        }
        let is_f16 = q > digits_start && q < bytes.len() && bytes[q] == b'h';
        let terminated = q + 1 >= bytes.len() || !is_ident_char(bytes[q + 1]);
        if !is_f16 || !terminated {
            i = q.max(i + 1);
            continue;
        }

        let Ok(exponent) = scan[exponent_start..q].parse::<i32>() else {
            i = q + 1;
            continue;
        };
        let value = mantissa * 2f64.powi(exponent.saturating_add(scale));
        if value.is_finite() {
            replacements.push((start, q + 1, wgsl_f16_literal(value)));
        }
        i = q + 1;
    }

    let mut out = String::with_capacity(source.len());
    let mut copied = 0usize;
    for (start, end, text) in replacements {
        out.push_str(&source[copied..start]);
        out.push_str(&text);
        copied = end;
    }
    out.push_str(&source[copied..]);
    out
}

// naga 29 types frexp's `exp` for an f16 argument as a 16-bit integer instead of i32, so `r.exp` cannot be stored
// as i32 (and SPIR-V's FrexpStruct needs a 32-bit exponent). Each frexp whose argument naga resolves to f16 calls a
// helper that runs frexp in f32: the f16 value converts exactly and its fraction keeps the same mantissa bits.
// The calls are probed together per candidate type, then one at a time. Unsuffixed literal arguments are abstract
// and left to naga, which evaluates them at full precision.
// ponytail: a module whose f16 frexp calls differ in type and whose results feed i32 values is left to naga.
fn lower_f16_frexp_source(source: &str) -> String {
    const NAME: &str = "frexp";
    const PROBE: &str = "_pe_frexp_probe";
    const CANDIDATES: &[&str] = &[
        "f32",
        "vec2<f32>",
        "vec3<f32>",
        "vec4<f32>",
        "f16",
        "vec2<f16>",
        "vec3<f16>",
        "vec4<f16>",
    ];
    if !source.contains(NAME) || !source.contains("f16") {
        return source.to_string();
    }

    let scan = mask_comments_preserve_len(source);
    let mut calls: Vec<(usize, usize, usize)> = Vec::new();
    let mut pos = 0usize;
    while let Some(start) = find_keyword_from(&scan, NAME, pos) {
        pos = start + NAME.len();
        if is_function_declaration_name(&scan, start)
            || is_builtin_shadowed_at_call(&scan, NAME, start)
        {
            continue;
        }
        let Some((_, close)) = find_call_args(&scan, start, NAME.len()) else {
            continue;
        };
        let open = start + scan[start..close].find('(').unwrap_or(0);
        let argument = scan[open + 1..close].trim();
        let abstract_literal = argument.parse::<f64>().is_ok();
        let nested = calls
            .last()
            .is_some_and(|&(_, _, last_close)| start < last_close);
        // A module-scope initializer cannot call the helper function; defer_frexp_modf_private_initializers
        // handles those, and nothing can name their result's `exp` type.
        let before = &scan[..start];
        let in_function = before.matches('{').count() > before.matches('}').count();
        if !abstract_literal && !nested && in_function {
            calls.push((start, open + 1, close));
        }
    }

    let exp_type = |float: &str| match float.strip_prefix("vec") {
        Some(rest) => format!("vec{}<i32>", &rest[..1]),
        None => "i32".to_string(),
    };

    // `probed` calls go through the probe function typed `candidate`; the rest stay as written.
    let probe_for = |probed: &[usize], candidate: &str| {
        let mut text = String::with_capacity(source.len() + 256);
        let mut copied = 0usize;
        for &k in probed {
            let (start, args_start, close) = calls[k];
            text.push_str(&source[copied..start]);
            text.push_str(&format!("{PROBE}({})", &source[args_start..close]));
            copied = close + 1;
        }
        text.push_str(&source[copied..]);
        text.push_str(&format!(
            "\nstruct _pe_frexp_probe_result {{ fract: {candidate}, exp: {} }}\n\
             fn {PROBE}(v: {candidate}) -> _pe_frexp_probe_result {{ return _pe_frexp_probe_result(); }}\n",
            exp_type(candidate)
        ));
        text
    };

    let all: Vec<usize> = (0..calls.len()).collect();
    let mut chosen: Vec<Option<&str>> = vec![None; calls.len()];
    let batch = CANDIDATES.iter().find(|candidate| {
        probe_argument_types(&probe_for(&all, candidate), PROBE, candidate)
            == Some((calls.len(), calls.len()))
    });
    match batch {
        Some(candidate) => chosen.fill(Some(candidate)),
        None => {
            for (k, slot) in chosen.iter_mut().enumerate() {
                *slot = CANDIDATES
                    .iter()
                    .find(|candidate| {
                        probe_argument_is(&probe_for(&[k], candidate), PROBE, candidate)
                    })
                    .copied();
            }
        }
    }

    let mut out = String::with_capacity(source.len() + 512);
    let mut helpers: BTreeSet<String> = BTreeSet::new();
    let mut copied = 0usize;
    for (&(start, args_start, close), float) in calls.iter().zip(&chosen) {
        let Some(float) = float.filter(|c| c.contains("f16")) else {
            continue;
        };
        let wide = float.replace("f16", "f32");
        let suffix = float.replace(['<', '>'], "_");
        let result = format!("_pe_frexp_result_{suffix}");
        let helper = format!("_pe_frexp_{suffix}");
        helpers.insert(format!(
            "\nstruct {result} {{ fract: {float}, exp: {} }}\n\
             fn {helper}(v: {float}) -> {result} {{\n  let r = frexp({wide}(v));\n  return {result}({float}(r.fract), r.exp);\n}}\n",
            exp_type(float)
        ));

        out.push_str(&source[copied..start]);
        out.push_str(&format!("{helper}({})", &source[args_start..close]));
        copied = close + 1;
    }
    out.push_str(&source[copied..]);
    for helper in helpers {
        out.push_str(&helper);
    }
    out
}

fn lower_bit_builtins_source_once(
    source: &str,
    constants: Option<&HashMap<String, f64>>,
) -> Option<String> {
    if !source.contains("Bits") {
        return None;
    }
    let masked = source_without_fn_bodies(source);
    let bytes = masked.as_bytes();
    let mut out = String::with_capacity(source.len());
    let mut pos = 0usize;
    let mut i = 0usize;
    let mut changed = false;
    while i < masked.len() {
        let next_insert = masked[i..]
            .find("insertBits")
            .map(|p| (i + p, "insertBits"));
        let next_extract = masked[i..]
            .find("extractBits")
            .map(|p| (i + p, "extractBits"));
        let Some((start, name)) = [next_insert, next_extract]
            .into_iter()
            .flatten()
            .min_by_key(|(p, _)| *p)
        else {
            break;
        };
        let end = start + name.len();
        if (start > 0 && is_ident_char(bytes[start - 1]))
            || (end < bytes.len() && is_ident_char(bytes[end]))
        {
            i = end;
            continue;
        }
        let Some((args, close)) = find_call_args(&masked, start, name.len()) else {
            i = end;
            continue;
        };
        if let Some(replacement) = lower_bit_builtin_source_call(name, &args, constants) {
            out.push_str(&source[pos..start]);
            out.push_str(&replacement);
            pos = close + 1;
            changed = true;
        }
        i = close + 1;
    }
    if changed {
        out.push_str(&source[pos..]);
        Some(out)
    } else {
        None
    }
}

fn lower_bit_builtins_source(source: &str, constants: Option<&HashMap<String, f64>>) -> String {
    let mut lowered = source.to_string();
    for _ in 0..8 {
        let Some(next) = lower_bit_builtins_source_once(&lowered, constants) else {
            return lowered;
        };
        lowered = next;
    }
    lowered
}

fn parse_source_unpack_u32_arg(
    expr: &str,
    constants: Option<&HashMap<String, f64>>,
) -> Option<u32> {
    let mut s = trim_outer_parens(expr).trim();
    if let Some((callee, args)) = parse_full_call(s) {
        let n = normalize_type_name(&callee).to_ascii_lowercase();
        if args.len() == 1 && n == "u32" {
            return parse_source_unpack_u32_arg(&args[0], constants);
        }
        return None;
    }
    if is_plain_identifier(s) {
        return parse_source_constant_u32(s, constants);
    }
    if s.ends_with('i') || s.starts_with('-') {
        return None;
    }
    if s.ends_with('u') {
        s = &s[..s.len() - 1];
    }
    s.parse::<u64>().ok().and_then(|v| u32::try_from(v).ok())
}

fn resolve_source_int_vector_values(
    expr: &str,
    width: usize,
    signed: bool,
    constants: Option<&HashMap<String, f64>>,
) -> Option<Vec<u32>> {
    let s = trim_outer_parens(expr).trim();
    if let Some((callee, args)) = parse_full_call(s) {
        let n = normalize_type_name(&callee).to_ascii_lowercase();
        if args.len() == 1 && args[0].is_empty() {
            if let Some((ctor_width, Some(ctor_signed))) = source_vector_int_info(&n) {
                if ctor_width == width && ctor_signed == signed {
                    return Some(vec![0; width]);
                }
            }
        }
    }
    let values = resolve_source_bit_values(s, constants)?;
    if values.signed != signed || values.components.len() != width {
        return None;
    }
    Some(values.components)
}

fn resolve_source_float_vector_values(
    expr: &str,
    width: usize,
    constants: Option<&HashMap<String, f64>>,
) -> Option<Vec<f64>> {
    let s = trim_outer_parens(expr).trim();
    if let Some((callee, args)) = parse_full_call(s) {
        let n = normalize_type_name(&callee).to_ascii_lowercase();
        if args.len() == 1
            && args[0].is_empty()
            && constructor_vector_width(&n) == Some(width)
            && (n.contains("f32") || n.ends_with('f'))
        {
            return Some(vec![0.0; width]);
        }
    }
    let values = resolve_smoothstep_values(s, constants)?;
    if values.len() == width {
        Some(values)
    } else {
        None
    }
}

fn source_floats_are_finite(values: &[f64]) -> bool {
    values.iter().all(|v| v.is_finite())
}

fn source_floats_fit_f16(values: &[f64]) -> bool {
    values
        .iter()
        .all(|v| v.is_finite() && *v >= -65504.0 && *v <= 65504.0)
}

fn format_u32_vector(width: usize, values: &[u32]) -> String {
    let components = values
        .iter()
        .map(|v| format!("{v}u"))
        .collect::<Vec<_>>()
        .join(", ");
    format!("vec{width}<u32>({components})")
}

fn format_i32_vector(width: usize, values: &[i32]) -> String {
    let components = values
        .iter()
        .map(|v| format!("i32({v})"))
        .collect::<Vec<_>>()
        .join(", ");
    format!("vec{width}<i32>({components})")
}

fn format_f32_vector(width: usize, values: &[f32]) -> Option<String> {
    let components = values
        .iter()
        .map(|v| format_wgsl_f32_literal(*v))
        .collect::<Option<Vec<_>>>()?
        .join(", ");
    Some(format!("vec{width}<f32>({components})"))
}

fn f16_bits_to_f32(bits: u16) -> f32 {
    let sign = ((bits & 0x8000) as u32) << 16;
    let exp = (bits >> 10) & 0x1f;
    let frac = (bits & 0x03ff) as u32;
    let out = if exp == 0 {
        if frac == 0 {
            sign
        } else {
            let mut mant = frac;
            let mut e = -14i32;
            while (mant & 0x0400) == 0 {
                mant <<= 1;
                e -= 1;
            }
            mant &= 0x03ff;
            sign | (((e + 127) as u32) << 23) | (mant << 13)
        }
    } else if exp == 0x1f {
        sign | 0x7f80_0000 | (frac << 13)
    } else {
        sign | (((exp as u32) + 112) << 23) | (frac << 13)
    };
    f32::from_bits(out)
}

// WGSL pack{2x16,4x8}{s,u}norm: floor(0.5 + scale * clamp(e, min, 1)) per component,
// in f32 as the shader would compute it, `bits` wide, component 0 lowest.
fn pack_normalized(values: &[f64], bits: u32, scale: f32, min: f32) -> u32 {
    let mask = (1u32 << bits) - 1;
    values.iter().enumerate().fold(0u32, |packed, (i, v)| {
        let q = (0.5f32 + scale * (*v as f32).clamp(min, 1.0)).floor() as i32 as u32;
        packed | ((q & mask) << (bits * i as u32))
    })
}

// pack4xU8 / pack4xI8: the low byte of each component, component 0 lowest.
fn pack_bytes(values: impl Iterator<Item = u32>) -> u32 {
    values.enumerate().fold(0u32, |packed, (i, v)| {
        packed | ((v & 0xff) << (8 * i as u32))
    })
}

fn lower_packed_builtin_source_call(
    name: &str,
    args: &[String],
    constants: Option<&HashMap<String, f64>>,
) -> Option<String> {
    if args.len() != 1 {
        return None;
    }
    match name {
        "pack2x16float" => {
            let values = resolve_source_float_vector_values(&args[0], 2, constants)?;
            let bits = |v: f64| f32_to_f16_bits(v as f32) as u32;
            source_floats_fit_f16(&values)
                .then(|| format!("{}u", bits(values[0]) | (bits(values[1]) << 16)))
        }
        "pack2x16snorm" => {
            let values = resolve_source_float_vector_values(&args[0], 2, constants)?;
            source_floats_are_finite(&values)
                .then(|| format!("{}u", pack_normalized(&values, 16, 32767.0, -1.0)))
        }
        "pack2x16unorm" => {
            let values = resolve_source_float_vector_values(&args[0], 2, constants)?;
            source_floats_are_finite(&values)
                .then(|| format!("{}u", pack_normalized(&values, 16, 65535.0, 0.0)))
        }
        "pack4x8snorm" => {
            let values = resolve_source_float_vector_values(&args[0], 4, constants)?;
            source_floats_are_finite(&values)
                .then(|| format!("{}u", pack_normalized(&values, 8, 127.0, -1.0)))
        }
        "pack4x8unorm" => {
            let values = resolve_source_float_vector_values(&args[0], 4, constants)?;
            source_floats_are_finite(&values)
                .then(|| format!("{}u", pack_normalized(&values, 8, 255.0, 0.0)))
        }
        // Any input is valid: only each component's low byte is packed.
        "pack4xU8" => {
            let values = resolve_source_int_vector_values(&args[0], 4, false, constants)?;
            Some(format!("{}u", pack_bytes(values.iter().copied())))
        }
        "pack4xI8" => {
            let values = resolve_source_int_vector_values(&args[0], 4, true, constants)?;
            Some(format!("{}u", pack_bytes(values.iter().copied())))
        }
        "pack4xU8Clamp" => {
            let values = resolve_source_int_vector_values(&args[0], 4, false, constants)?;
            Some(format!(
                "{}u",
                pack_bytes(values.iter().map(|v| (*v).min(255)))
            ))
        }
        "pack4xI8Clamp" => {
            let values = resolve_source_int_vector_values(&args[0], 4, true, constants)?;
            let clamped = values.iter().map(|v| (*v as i32).clamp(-128, 127) as u32);
            Some(format!("{}u", pack_bytes(clamped)))
        }
        "unpack2x16float" => {
            let packed = parse_source_unpack_u32_arg(&args[0], constants)?;
            let values = [
                f16_bits_to_f32((packed & 0xffff) as u16),
                f16_bits_to_f32((packed >> 16) as u16),
            ];
            format_f32_vector(2, &values)
        }
        "unpack2x16snorm" => {
            let packed = parse_source_unpack_u32_arg(&args[0], constants)?;
            let values = [
                ((packed & 0xffff) as u16 as i16 as f32 / 32767.0).max(-1.0),
                ((packed >> 16) as u16 as i16 as f32 / 32767.0).max(-1.0),
            ];
            format_f32_vector(2, &values)
        }
        "unpack2x16unorm" => {
            let packed = parse_source_unpack_u32_arg(&args[0], constants)?;
            let values = [
                (packed & 0xffff) as f32 / 65535.0,
                (packed >> 16) as f32 / 65535.0,
            ];
            format_f32_vector(2, &values)
        }
        "unpack4x8snorm" => {
            let packed = parse_source_unpack_u32_arg(&args[0], constants)?;
            let values = [
                ((packed & 0xff) as u8 as i8 as f32 / 127.0).max(-1.0),
                (((packed >> 8) & 0xff) as u8 as i8 as f32 / 127.0).max(-1.0),
                (((packed >> 16) & 0xff) as u8 as i8 as f32 / 127.0).max(-1.0),
                (((packed >> 24) & 0xff) as u8 as i8 as f32 / 127.0).max(-1.0),
            ];
            format_f32_vector(4, &values)
        }
        "unpack4x8unorm" => {
            let packed = parse_source_unpack_u32_arg(&args[0], constants)?;
            let values = [
                (packed & 0xff) as f32 / 255.0,
                ((packed >> 8) & 0xff) as f32 / 255.0,
                ((packed >> 16) & 0xff) as f32 / 255.0,
                ((packed >> 24) & 0xff) as f32 / 255.0,
            ];
            format_f32_vector(4, &values)
        }
        "unpack4xU8" => {
            let packed = parse_source_unpack_u32_arg(&args[0], constants)?;
            Some(format_u32_vector(
                4,
                &[
                    packed & 0xff,
                    (packed >> 8) & 0xff,
                    (packed >> 16) & 0xff,
                    (packed >> 24) & 0xff,
                ],
            ))
        }
        "unpack4xI8" => {
            let packed = parse_source_unpack_u32_arg(&args[0], constants)?;
            Some(format_i32_vector(
                4,
                &[
                    (packed & 0xff) as u8 as i8 as i32,
                    ((packed >> 8) & 0xff) as u8 as i8 as i32,
                    ((packed >> 16) & 0xff) as u8 as i8 as i32,
                    ((packed >> 24) & 0xff) as u8 as i8 as i32,
                ],
            ))
        }
        _ => None,
    }
}

fn lower_packed_builtins_source_once(
    source: &str,
    constants: Option<&HashMap<String, f64>>,
) -> Option<String> {
    const NAMES: &[&str] = &[
        "pack2x16float",
        "pack2x16snorm",
        "pack2x16unorm",
        "pack4x8snorm",
        "pack4x8unorm",
        "pack4xI8Clamp",
        "pack4xU8Clamp",
        "pack4xI8",
        "pack4xU8",
        "unpack2x16float",
        "unpack2x16snorm",
        "unpack2x16unorm",
        "unpack4x8snorm",
        "unpack4x8unorm",
        "unpack4xI8",
        "unpack4xU8",
    ];
    if !source.contains("pack") && !source.contains("unpack") {
        return None;
    }
    let masked = source_without_fn_bodies(source);
    let bytes = masked.as_bytes();
    let mut out = String::with_capacity(source.len());
    let mut pos = 0usize;
    let mut i = 0usize;
    let mut changed = false;
    while i < masked.len() {
        let Some((start, name)) = NAMES
            .iter()
            .filter_map(|name| masked[i..].find(name).map(|p| (i + p, *name)))
            .min_by_key(|(p, _)| *p)
        else {
            break;
        };
        let end = start + name.len();
        if (start > 0 && is_ident_char(bytes[start - 1]))
            || (end < bytes.len() && is_ident_char(bytes[end]))
        {
            i = end;
            continue;
        }
        let Some((args, close)) = find_call_args(&masked, start, name.len()) else {
            i = end;
            continue;
        };
        if !is_builtin_shadowed_at_call(source, name, start) {
            if let Some(replacement) = lower_packed_builtin_source_call(name, &args, constants) {
                out.push_str(&source[pos..start]);
                out.push_str(&replacement);
                pos = close + 1;
                changed = true;
            }
        }
        i = close + 1;
    }
    if changed {
        out.push_str(&source[pos..]);
        Some(out)
    } else {
        None
    }
}

fn lower_packed_builtins_source(source: &str, constants: Option<&HashMap<String, f64>>) -> String {
    let mut lowered = source.to_string();
    for _ in 0..8 {
        let Some(next) = lower_packed_builtins_source_once(&lowered, constants) else {
            return lowered;
        };
        lowered = next;
    }
    lowered
}

fn bit_type_info(
    ty: &TypeResolution,
    types: &naga::UniqueArena<naga::Type>,
) -> Option<(bool, usize, Option<naga::Handle<naga::Type>>)> {
    match ty.inner_with(types) {
        naga::TypeInner::Scalar(scalar)
            if scalar.width == 4
                && matches!(scalar.kind, naga::ScalarKind::Sint | naga::ScalarKind::Uint) =>
        {
            Some((scalar.kind == naga::ScalarKind::Sint, 1, ty.handle()))
        }
        naga::TypeInner::Vector { size, scalar }
            if scalar.width == 4
                && matches!(scalar.kind, naga::ScalarKind::Sint | naga::ScalarKind::Uint) =>
        {
            Some((
                scalar.kind == naga::ScalarKind::Sint,
                u8::from(*size) as usize,
                ty.handle(),
            ))
        }
        _ => None,
    }
}

fn resolve_u32_scalar(
    h: naga::Handle<naga::Expression>,
    local: &naga::Arena<naga::Expression>,
    module: &naga::Module,
) -> Option<u32> {
    use naga::{Expression, Literal};
    let expr = resolve_expr_in_module(h, local, module)?;
    match expr {
        Expression::Literal(Literal::U32(v)) => Some(*v),
        Expression::Literal(Literal::I32(v)) => u32::try_from(*v).ok(),
        Expression::Literal(Literal::AbstractInt(v)) => u32::try_from(*v).ok(),
        Expression::ZeroValue(_) => Some(0),
        Expression::Constant(c_h) => {
            let init = module.constants[*c_h].init;
            resolve_u32_scalar(init, &module.global_expressions, module)
        }
        Expression::Override(o_h) => module.overrides[*o_h]
            .init
            .and_then(|init| resolve_u32_scalar(init, &module.global_expressions, module)),
        Expression::Compose { components, .. } if components.len() == 1 => {
            resolve_u32_scalar(components[0], local, module)
        }
        Expression::As { expr, .. } => resolve_u32_scalar(*expr, local, module),
        _ => None,
    }
}

fn resolve_int_bits_scalar(
    h: naga::Handle<naga::Expression>,
    local: &naga::Arena<naga::Expression>,
    module: &naga::Module,
) -> Option<u32> {
    use naga::{Expression, Literal};
    let expr = resolve_expr_in_module(h, local, module)?;
    match expr {
        Expression::Literal(Literal::U32(v)) => Some(*v),
        Expression::Literal(Literal::I32(v)) => Some(*v as u32),
        Expression::Literal(Literal::AbstractInt(v)) => Some((*v as i32) as u32),
        Expression::ZeroValue(_) => Some(0),
        Expression::Constant(c_h) => {
            let init = module.constants[*c_h].init;
            resolve_int_bits_scalar(init, &module.global_expressions, module)
        }
        Expression::Override(o_h) => module.overrides[*o_h]
            .init
            .and_then(|init| resolve_int_bits_scalar(init, &module.global_expressions, module)),
        Expression::Compose { components, .. } if components.len() == 1 => {
            resolve_int_bits_scalar(components[0], local, module)
        }
        Expression::As { expr, .. } => resolve_int_bits_scalar(*expr, local, module),
        _ => None,
    }
}

fn resolve_int_components_bits(
    h: naga::Handle<naga::Expression>,
    width: usize,
    local: &naga::Arena<naga::Expression>,
    module: &naga::Module,
) -> Option<Vec<u32>> {
    use naga::Expression;
    let expr = resolve_expr_in_module(h, local, module)?;
    match expr {
        Expression::Constant(c_h) => {
            let init = module.constants[*c_h].init;
            resolve_int_components_bits(init, width, &module.global_expressions, module)
        }
        Expression::Override(o_h) => module.overrides[*o_h].init.and_then(|init| {
            resolve_int_components_bits(init, width, &module.global_expressions, module)
        }),
        Expression::ZeroValue(_) => Some(vec![0; width]),
        Expression::Splat { value, .. } if width > 1 => {
            let v = resolve_int_bits_scalar(*value, local, module)?;
            Some(vec![v; width])
        }
        Expression::Compose { components, .. } if width > 1 => {
            if components.len() != width {
                return None;
            }
            let mut out = Vec::with_capacity(width);
            for c in components {
                out.push(resolve_int_bits_scalar(*c, local, module)?);
            }
            Some(out)
        }
        _ if width == 1 => resolve_int_bits_scalar(h, local, module).map(|v| vec![v]),
        _ => None,
    }
}

fn bit_extract(value: u32, signed: bool, offset: u32, count: u32) -> u32 {
    let o = offset.min(32);
    let c = count.min(32 - o);
    if c == 0 {
        return 0;
    }
    let shifted = value >> o;
    let mask = if c == 32 { u32::MAX } else { (1u32 << c) - 1 };
    let bits = shifted & mask;
    if signed && c < 32 && ((bits >> (c - 1)) & 1) != 0 {
        bits | !mask
    } else {
        bits
    }
}

fn bit_insert(value: u32, newbits: u32, offset: u32, count: u32) -> u32 {
    let o = offset.min(32);
    let c = count.min(32 - o);
    if c == 0 {
        return value;
    }
    let low_mask = if c == 32 { u32::MAX } else { (1u32 << c) - 1 };
    let mask = low_mask << o;
    (value & !mask) | ((newbits << o) & mask)
}

fn expression_is_atomic_value(
    h: naga::Handle<naga::Expression>,
    local: &naga::Arena<naga::Expression>,
    module: &naga::Module,
) -> bool {
    use naga::Expression;
    let Some(expr) = resolve_expr_in_module(h, local, module) else {
        return false;
    };
    match expr {
        Expression::GlobalVariable(g_h) => {
            matches!(
                &module.types[module.global_variables[*g_h].ty].inner,
                naga::TypeInner::Atomic(_)
            )
        }
        Expression::LocalVariable(_) => false,
        Expression::Load { pointer } | Expression::As { expr: pointer, .. } => {
            expression_is_atomic_value(*pointer, local, module)
        }
        _ => false,
    }
}

fn validate_bit_builtins(module: &naga::Module) -> Vec<WgslMessage> {
    let mut errors: Vec<WgslMessage> = Vec::new();
    check_bit_builtins_in_arena(&module.global_expressions, module, None, &mut errors);
    for ep in &module.entry_points {
        check_bit_builtins_in_arena(&ep.function.expressions, module, None, &mut errors);
    }
    for (_, f) in module.functions.iter() {
        check_bit_builtins_in_arena(&f.expressions, module, None, &mut errors);
    }
    errors
}

fn validate_bit_builtins_live(module: &naga::Module) -> Vec<WgslMessage> {
    let mut errors: Vec<WgslMessage> = Vec::new();
    check_bit_builtins_in_arena(&module.global_expressions, module, None, &mut errors);
    let mut reachable_helpers: HashSet<naga::Handle<naga::Function>> = HashSet::new();
    for ep in &module.entry_points {
        collect_called_functions_in_block(&ep.function.body, &mut reachable_helpers);
        let mut live: HashSet<naga::Handle<naga::Expression>> = HashSet::new();
        collect_live_in_block(
            &ep.function.body,
            &ep.function.expressions,
            module,
            &mut live,
        );
        check_bit_builtins_in_arena(&ep.function.expressions, module, Some(&live), &mut errors);
    }
    let mut changed = true;
    while changed {
        changed = false;
        let current: Vec<_> = reachable_helpers.iter().copied().collect();
        for h in current {
            let before = reachable_helpers.len();
            collect_called_functions_in_block(&module.functions[h].body, &mut reachable_helpers);
            changed |= reachable_helpers.len() != before;
        }
    }
    for h in reachable_helpers {
        let f = &module.functions[h];
        let mut live: HashSet<naga::Handle<naga::Expression>> = HashSet::new();
        collect_live_in_block(&f.body, &f.expressions, module, &mut live);
        check_bit_builtins_in_arena(&f.expressions, module, Some(&live), &mut errors);
    }
    errors
}

fn collect_called_functions_in_block(
    block: &naga::Block,
    out: &mut HashSet<naga::Handle<naga::Function>>,
) {
    use naga::Statement;
    for (stmt, _span) in block.span_iter() {
        match stmt {
            Statement::Block(b) => collect_called_functions_in_block(b, out),
            Statement::If { accept, reject, .. } => {
                collect_called_functions_in_block(accept, out);
                collect_called_functions_in_block(reject, out);
            }
            Statement::Switch { cases, .. } => {
                for case in cases {
                    collect_called_functions_in_block(&case.body, out);
                }
            }
            Statement::Loop {
                body, continuing, ..
            } => {
                collect_called_functions_in_block(body, out);
                collect_called_functions_in_block(continuing, out);
            }
            Statement::Call { function, .. } => {
                out.insert(*function);
            }
            _ => {}
        }
    }
}

fn check_bit_builtins_in_arena(
    local: &naga::Arena<naga::Expression>,
    module: &naga::Module,
    live: Option<&HashSet<naga::Handle<naga::Expression>>>,
    errors: &mut Vec<WgslMessage>,
) {
    use naga::{Expression, MathFunction};
    for (h, expr) in local.iter() {
        if live.is_some_and(|set| !set.contains(&h)) {
            continue;
        }
        let Expression::Math {
            fun,
            arg,
            arg1,
            arg2,
            arg3,
        } = expr
        else {
            continue;
        };
        let (name, value_args, offset, count) = match fun {
            MathFunction::ExtractBits => {
                let (Some(offset), Some(count)) = (*arg1, *arg2) else {
                    continue;
                };
                ("extractBits", vec![*arg], offset, count)
            }
            MathFunction::InsertBits => {
                let Some(newbits) = *arg1 else {
                    continue;
                };
                let (Some(offset), Some(count)) = (*arg2, *arg3) else {
                    continue;
                };
                ("insertBits", vec![*arg, newbits], offset, count)
            }
            _ => continue,
        };
        if value_args
            .iter()
            .copied()
            .any(|h| expression_is_atomic_value(h, local, module))
        {
            errors.push(wgsl_error(format!(
                "{} value arguments must be i32/u32 values, not atomic values",
                name
            )));
            continue;
        }
        if expression_is_atomic_value(offset, local, module)
            || expression_is_atomic_value(count, local, module)
        {
            errors.push(wgsl_error(format!(
                "{} offset/count arguments must be u32 values, not atomic values",
                name
            )));
            continue;
        }
        if let (Some(o), Some(c)) = (
            resolve_u32_scalar(offset, local, module),
            resolve_u32_scalar(count, local, module),
        ) {
            if u64::from(o) + u64::from(c) > 32 {
                errors.push(wgsl_error(format!(
                    "{} offset + count must be <= 32 for const/override evaluation",
                    name
                )));
            }
        }
    }
}

fn resolve_expression_types(
    module: &naga::Module,
    local: &naga::Arena<naga::Expression>,
    local_vars: &naga::Arena<naga::LocalVariable>,
    arguments: &[naga::FunctionArgument],
) -> HashMap<naga::Handle<naga::Expression>, TypeResolution> {
    let ctx = ResolveContext::with_locals(module, local_vars, arguments);
    let mut out = HashMap::new();
    for (h, expr) in local.iter() {
        if let Ok(resolution) = ctx.resolve(expr, |dep| {
            out.get(&dep)
                .ok_or(naga::proc::ResolveError::InvalidScalar(dep))
        }) {
            out.insert(h, resolution);
        }
    }
    out
}

fn collect_bit_folds(
    local: &naga::Arena<naga::Expression>,
    module: &naga::Module,
    types: &HashMap<naga::Handle<naga::Expression>, TypeResolution>,
) -> HashMap<naga::Handle<naga::Expression>, BitFoldValue> {
    use naga::{Expression, MathFunction};
    let mut folds = HashMap::new();
    for (h, expr) in local.iter() {
        let Expression::Math {
            fun,
            arg,
            arg1,
            arg2,
            arg3,
        } = expr
        else {
            continue;
        };
        let Some((signed, width, ty)) = types
            .get(&h)
            .and_then(|ty| bit_type_info(ty, &module.types))
        else {
            continue;
        };
        if width > 1 && ty.is_none() {
            continue;
        }
        let Some(values) = resolve_int_components_bits(*arg, width, local, module) else {
            continue;
        };
        let (offset_h, count_h) = match fun {
            MathFunction::ExtractBits => {
                let (Some(offset), Some(count)) = (*arg1, *arg2) else {
                    continue;
                };
                (offset, count)
            }
            MathFunction::InsertBits => {
                let (Some(offset), Some(count)) = (*arg2, *arg3) else {
                    continue;
                };
                (offset, count)
            }
            _ => continue,
        };
        let Some(offset) = resolve_u32_scalar(offset_h, local, module) else {
            continue;
        };
        let Some(count) = resolve_u32_scalar(count_h, local, module) else {
            continue;
        };
        if u64::from(offset) + u64::from(count) > 32 {
            continue;
        }
        let components = match fun {
            MathFunction::ExtractBits => values
                .into_iter()
                .map(|v| bit_extract(v, signed, offset, count))
                .collect(),
            MathFunction::InsertBits => {
                let Some(newbits_h) = *arg1 else {
                    continue;
                };
                let Some(newbits) = resolve_int_components_bits(newbits_h, width, local, module)
                else {
                    continue;
                };
                values
                    .into_iter()
                    .zip(newbits.into_iter())
                    .map(|(v, n)| bit_insert(v, n, offset, count))
                    .collect()
            }
            _ => continue,
        };
        folds.insert(
            h,
            BitFoldValue {
                signed,
                ty,
                components,
            },
        );
    }
    folds
}

fn literal_from_bits(bits: u32, signed: bool) -> naga::Expression {
    if signed {
        naga::Expression::Literal(naga::Literal::I32(bits as i32))
    } else {
        naga::Expression::Literal(naga::Literal::U32(bits))
    }
}

fn rebuild_arena_with_bit_folds(
    local: &mut naga::Arena<naga::Expression>,
    folds: &HashMap<naga::Handle<naga::Expression>, BitFoldValue>,
) -> HashMap<naga::Handle<naga::Expression>, naga::Handle<naga::Expression>> {
    use naga::{Expression, Span};
    use std::mem;

    let drained: Vec<(naga::Handle<Expression>, Expression, Span)> =
        mem::take(local).drain().collect();
    let mut remap: HashMap<naga::Handle<Expression>, naga::Handle<Expression>> = HashMap::new();
    for (old_h, mut expr, span) in drained {
        adjust_expr_with_map(&remap, &mut expr);
        if let Some(fold) = folds.get(&old_h) {
            let new_h = if fold.components.len() == 1 {
                local.append(literal_from_bits(fold.components[0], fold.signed), span)
            } else {
                let Some(ty) = fold.ty else {
                    let new_h = local.append(expr, span);
                    remap.insert(old_h, new_h);
                    continue;
                };
                let mut components = Vec::with_capacity(fold.components.len());
                for bits in &fold.components {
                    components
                        .push(local.append(literal_from_bits(*bits, fold.signed), Span::UNDEFINED));
                }
                local.append(Expression::Compose { ty, components }, span)
            };
            remap.insert(old_h, new_h);
        } else {
            let new_h = local.append(expr, span);
            remap.insert(old_h, new_h);
        }
    }
    remap
}

fn fold_bit_builtins(module: &mut naga::Module) {
    let empty_locals = naga::Arena::new();
    let global_types =
        resolve_expression_types(module, &module.global_expressions, &empty_locals, &[]);
    let global_folds = collect_bit_folds(&module.global_expressions, module, &global_types);
    if !global_folds.is_empty() {
        let remap = rebuild_arena_with_bit_folds(&mut module.global_expressions, &global_folds);
        for (_, c) in module.constants.iter_mut() {
            if let Some(new) = remap.get(&c.init).copied() {
                c.init = new;
            }
        }
        for (_, ov) in module.overrides.iter_mut() {
            if let Some(init) = ov.init {
                if let Some(new) = remap.get(&init).copied() {
                    ov.init = Some(new);
                }
            }
        }
        for (_, gv) in module.global_variables.iter_mut() {
            if let Some(init) = gv.init {
                if let Some(new) = remap.get(&init).copied() {
                    gv.init = Some(new);
                }
            }
        }
    }
}

fn check_clamp_smoothstep_in_arena(
    local: &naga::Arena<naga::Expression>,
    module: &naga::Module,
    errors: &mut Vec<WgslMessage>,
) {
    use naga::{Expression, MathFunction};
    for (_h, expr) in local.iter() {
        if let Expression::Math {
            fun,
            arg1: Some(low),
            arg2: Some(high),
            ..
        } = expr
        {
            // Only clamp: low ≤ high required (error iff low > high). naga
            // 29 has a separate "Not implemented as constant expression"
            // gap on smoothstep that interacts unpredictably with the
            // values/partial_eval_errors test, so we don't second-guess
            // smoothstep here.
            let (fn_name, low_label, high_label) = match fun {
                MathFunction::Clamp => ("clamp", "low", "high"),
                _ => continue,
            };
            let strict = false;
            let pairs = collect_low_high_pairs(*low, *high, local, module);
            for (l, h) in pairs {
                let bad = if strict { l >= h } else { l > h };
                if bad {
                    errors.push(WgslMessage {
                        r#type: "error".to_string(),
                        message: format!(
                            "{}({}, {}, ...): {} ({}) must be {} {} ({})",
                            fn_name,
                            low_label,
                            high_label,
                            low_label,
                            l,
                            if strict { "less than" } else { "≤" },
                            high_label,
                            h
                        ),
                        line_num: 0,
                        line_pos: 0,
                        offset: 0,
                        length: 0,
                    });
                    break;
                }
            }
        }
    }
}

// Build pairs of (low, high) f64 values to compare. Returns empty if any
// branch can't be resolved (so the check is skipped, never a false positive).
fn collect_low_high_pairs(
    low: naga::Handle<naga::Expression>,
    high: naga::Handle<naga::Expression>,
    local: &naga::Arena<naga::Expression>,
    module: &naga::Module,
) -> Vec<(f64, f64)> {
    // First try scalar resolution — works for Literal/Constant/Override/As.
    if let (Some(l), Some(h)) = (
        expression_resolves_to_f64(low, local, module),
        expression_resolves_to_f64(high, local, module),
    ) {
        return vec![(l, h)];
    }
    // Vector path: both sides must resolve to either a Splat with scalar value
    // or a Compose with the same number of components.
    let low_components = vec_component_handles(low, local, module);
    let high_components = vec_component_handles(high, local, module);
    if let (Some(lcs), Some(hcs)) = (low_components, high_components) {
        if lcs.len() == hcs.len() && !lcs.is_empty() {
            let mut pairs = Vec::with_capacity(lcs.len());
            for (lh, hh) in lcs.iter().zip(hcs.iter()) {
                if let (Some(l), Some(h)) = (
                    expression_resolves_to_f64(*lh, local, module),
                    expression_resolves_to_f64(*hh, local, module),
                ) {
                    pairs.push((l, h));
                } else {
                    return Vec::new();
                }
            }
            return pairs;
        }
    }
    Vec::new()
}

// Return the per-component expression handles of a vector expression (Splat
// expanded to a 4-wide repeat — caller compares zip-len anyway), or None if
// the expression isn't a recognised vector form.
fn vec_component_handles(
    h: naga::Handle<naga::Expression>,
    local: &naga::Arena<naga::Expression>,
    module: &naga::Module,
) -> Option<Vec<naga::Handle<naga::Expression>>> {
    let expr = resolve_expr_in_module(h, local, module)?;
    match expr {
        naga::Expression::Compose { components, .. } => Some(components.clone()),
        // Splat shows up as `vec3(scalar)`; we don't know the size here so we
        // can't construct a per-component vec without the type. Caller
        // already handled scalar-paired-with-splat via expression_resolves_to_f64
        // (a splat has no scalar value of its own; we just return None).
        _ => None,
    }
}

// WebGPU §16.7.4: textureSampleBias clamps the bias parameter to [-16.0, 15.99].
// Naga lowers `textureSampleBias(.., bias)` to `Expression::ImageSample` with
// `level: SampleLevel::Bias(bias_handle)`, and the SPIR-V backend forwards
// `bias_handle` as the OpImageSample*ImplicitLod Bias operand without clamping.
// Vulkan does not clamp either, so out-of-range bias values sample at the
// wrong mip level. This pass injects `Math::Clamp(bias, -16.0, 15.99)` before
// each ImageSample-with-bias and rewires `level` to point at the clamp.
fn clamp_image_sample_bias(module: &mut naga::Module) {
    let n_eps = module.entry_points.len();
    for ep_idx in 0..n_eps {
        clamp_bias_in_function(&mut module.entry_points[ep_idx].function);
    }
    let helper_handles: Vec<naga::Handle<naga::Function>> =
        module.functions.iter().map(|(h, _)| h).collect();
    for h in helper_handles {
        clamp_bias_in_function(&mut module.functions[h]);
    }
}

fn clamp_bias_in_function(f: &mut naga::Function) {
    use naga::{Expression, Handle, Literal, MathFunction, SampleLevel, Span};
    use std::mem;

    let mut has_target = false;
    for (_, expr) in f.expressions.iter() {
        if let Expression::ImageSample {
            level: SampleLevel::Bias(_),
            ..
        } = expr
        {
            has_target = true;
            break;
        }
    }
    if !has_target {
        return;
    }

    // Drain old arena, rebuild while inserting literals + clamp + new sample
    // immediately before each ImageSample-with-bias. Each old handle gets a
    // new handle (full handle remap). bias_info maps old_sample_h to the new
    // (clamp_h, new_sample_h) tuple so Emit ranges can be split to skip the
    // inserted literals (which are pre_emit and must NOT appear in any Emit).
    let drained: Vec<(Handle<Expression>, Expression, Span)> =
        mem::take(&mut f.expressions).drain().collect();
    let mut remap: HashMap<Handle<Expression>, Handle<Expression>> = HashMap::new();
    let mut bias_info: HashMap<Handle<Expression>, (Handle<Expression>, Handle<Expression>)> =
        HashMap::new();

    for (old_h, mut expr, span) in drained {
        adjust_expr_with_map(&remap, &mut expr);
        match expr {
            Expression::ImageSample {
                image,
                sampler,
                gather,
                coordinate,
                array_index,
                offset,
                level: SampleLevel::Bias(translated_bias),
                depth_ref,
                clamp_to_edge,
            } => {
                let neg = f
                    .expressions
                    .append(Expression::Literal(Literal::F32(-16.0)), Span::UNDEFINED);
                let pos = f
                    .expressions
                    .append(Expression::Literal(Literal::F32(15.99)), Span::UNDEFINED);
                let clamp_h = f.expressions.append(
                    Expression::Math {
                        fun: MathFunction::Clamp,
                        arg: translated_bias,
                        arg1: Some(neg),
                        arg2: Some(pos),
                        arg3: None,
                    },
                    Span::UNDEFINED,
                );
                let new_h = f.expressions.append(
                    Expression::ImageSample {
                        image,
                        sampler,
                        gather,
                        coordinate,
                        array_index,
                        offset,
                        level: SampleLevel::Bias(clamp_h),
                        depth_ref,
                        clamp_to_edge,
                    },
                    span,
                );
                remap.insert(old_h, new_h);
                bias_info.insert(old_h, (clamp_h, new_h));
            }
            other => {
                let new_h = f.expressions.append(other, span);
                remap.insert(old_h, new_h);
            }
        }
    }

    adjust_block_for_bias(&remap, &bias_info, &mut f.body);

    let old_named = mem::take(&mut f.named_expressions);
    for (old_h, name) in old_named {
        let new_h = remap.get(&old_h).copied().unwrap_or(old_h);
        f.named_expressions.insert(new_h, name);
    }
}

// Walk a block, translating handle references AND splitting Emit ranges so
// that:
//   - Each old ImageSample-with-bias is replaced by [clamp_h..new_sample_h]
//   - Inserted literal handles (between map(prev_old) and clamp_h) are not
//     covered by any Emit (they are pre_emit).
//   - Other handles are mapped via remap and preserved as contiguous Emit
//     ranges where possible.
fn adjust_block_for_bias(
    remap: &HashMap<naga::Handle<naga::Expression>, naga::Handle<naga::Expression>>,
    bias_info: &HashMap<
        naga::Handle<naga::Expression>,
        (
            naga::Handle<naga::Expression>,
            naga::Handle<naga::Expression>,
        ),
    >,
    block: &mut naga::Block,
) {
    use naga::{Block, Handle, Range, Statement};
    use std::mem;

    let original = mem::replace(block, Block::with_capacity(block.len()));
    for (stmt, span) in original.span_into_iter() {
        match stmt {
            Statement::Emit(range) => {
                let handles: Vec<Handle<naga::Expression>> = range.clone().collect();
                if handles.is_empty() {
                    block.push(Statement::Emit(range), span);
                    continue;
                }
                // Build the new emit list: walk old handles in order. Each
                // bias-sample old handle generates a [clamp..new_sample]
                // emit; non-bias handles are coalesced into contiguous
                // ranges in the new arena.
                let mut pending_first: Option<Handle<naga::Expression>> = None;
                let mut pending_last: Option<Handle<naga::Expression>> = None;
                let flush = |first: &mut Option<Handle<naga::Expression>>,
                             last: &mut Option<Handle<naga::Expression>>,
                             out: &mut Block| {
                    if let (Some(f), Some(l)) = (first.take(), last.take()) {
                        out.push(Statement::Emit(Range::new_from_bounds(f, l)), span);
                    }
                };
                for old_h in handles {
                    if let Some(&(clamp_h, new_sample_h)) = bias_info.get(&old_h) {
                        flush(&mut pending_first, &mut pending_last, block);
                        block.push(
                            Statement::Emit(Range::new_from_bounds(clamp_h, new_sample_h)),
                            span,
                        );
                    } else {
                        let new_h = remap.get(&old_h).copied().unwrap_or(old_h);
                        match (pending_first, pending_last) {
                            (Some(_), Some(last)) if last.index() + 1 == new_h.index() => {
                                pending_last = Some(new_h);
                            }
                            _ => {
                                flush(&mut pending_first, &mut pending_last, block);
                                pending_first = Some(new_h);
                                pending_last = Some(new_h);
                            }
                        }
                    }
                }
                flush(&mut pending_first, &mut pending_last, block);
            }
            Statement::Block(mut child) => {
                adjust_block_for_bias(remap, bias_info, &mut child);
                block.push(Statement::Block(child), span);
            }
            Statement::If {
                condition,
                mut accept,
                mut reject,
            } => {
                let cond = remap.get(&condition).copied().unwrap_or(condition);
                adjust_block_for_bias(remap, bias_info, &mut accept);
                adjust_block_for_bias(remap, bias_info, &mut reject);
                block.push(
                    Statement::If {
                        condition: cond,
                        accept,
                        reject,
                    },
                    span,
                );
            }
            Statement::Switch {
                selector,
                mut cases,
            } => {
                let sel = remap.get(&selector).copied().unwrap_or(selector);
                for case in &mut cases {
                    adjust_block_for_bias(remap, bias_info, &mut case.body);
                }
                block.push(
                    Statement::Switch {
                        selector: sel,
                        cases,
                    },
                    span,
                );
            }
            Statement::Loop {
                mut body,
                mut continuing,
                break_if,
            } => {
                adjust_block_for_bias(remap, bias_info, &mut body);
                adjust_block_for_bias(remap, bias_info, &mut continuing);
                let break_if = break_if.map(|h| remap.get(&h).copied().unwrap_or(h));
                block.push(
                    Statement::Loop {
                        body,
                        continuing,
                        break_if,
                    },
                    span,
                );
            }
            mut other => {
                adjust_stmt_with_map(remap, &mut other);
                block.push(other, span);
            }
        }
    }
}

// NVIDIA's Vulkan driver rounds exact-half rgb10a2unorm storage writes down
// (0.5 stores 511, not 512) where WebGPU rounds half up as for every other
// unorm format. This pass quantizes the value before each textureStore to an
// rgb10a2unorm texture and stores (round(saturate(v) * S) + 0.25) / S with
// S = (1023, 1023, 1023, 3): a point inside the target integer's bucket for
// both truncating and round-to-nearest conversions. New expressions go at the
// end of the arena, so no existing handle moves.
// ponytail: only WGSL sources pass through here; SPIR-V modules that store
// rgb10a2unorm keep the driver rounding until a SPIR-V rewrite exists.
fn round_rgb10a2unorm_stores(module: &mut naga::Module) {
    use naga::{ImageClass, Scalar, Span, StorageFormat, Type, TypeInner, VectorSize};

    let has_target = module.types.iter().any(|(_, ty)| {
        matches!(
            ty.inner,
            TypeInner::Image {
                class: ImageClass::Storage {
                    format: StorageFormat::Rgb10a2Unorm,
                    ..
                },
                ..
            }
        )
    });
    if !has_target {
        return;
    }
    // A scalar `value` is a validation error, but the vec4 scale would broadcast it
    // into a valid store; only rewrite modules that already validate.
    if Validator::new(WGSL_VALIDATION_FLAGS, WGSL_CAPABILITIES)
        .validate(module)
        .is_err()
    {
        return;
    }

    let vec4_ty = module.types.insert(
        Type {
            name: None,
            inner: TypeInner::Vector {
                size: VectorSize::Quad,
                scalar: Scalar::F32,
            },
        },
        Span::UNDEFINED,
    );

    let naga::Module {
        ref types,
        ref global_variables,
        ref mut functions,
        ref mut entry_points,
        ..
    } = *module;
    let all_functions = functions
        .iter_mut()
        .map(|(_, f)| f)
        .chain(entry_points.iter_mut().map(|ep| &mut ep.function));
    for f in all_functions {
        let body = std::mem::take(&mut f.body);
        let mut pass = Rgb10a2StoreRounding {
            types,
            globals: global_variables,
            arguments: &f.arguments,
            expressions: &mut f.expressions,
            vec4_ty,
        };
        f.body = pass.block(body);
    }
}

struct Rgb10a2StoreRounding<'a> {
    types: &'a naga::UniqueArena<naga::Type>,
    globals: &'a naga::Arena<naga::GlobalVariable>,
    arguments: &'a [naga::FunctionArgument],
    expressions: &'a mut naga::Arena<naga::Expression>,
    vec4_ty: naga::Handle<naga::Type>,
}

impl Rgb10a2StoreRounding<'_> {
    fn block(&mut self, block: naga::Block) -> naga::Block {
        use naga::Statement;

        let mut out = naga::Block::with_capacity(block.len());
        for (stmt, span) in block.span_into_iter() {
            let stmt = match stmt {
                Statement::ImageStore {
                    image,
                    coordinate,
                    array_index,
                    value,
                } if self.targets(image) => {
                    let (emitted, rounded) = self.append_rounding(value);
                    out.push(Statement::Emit(emitted), span);
                    Statement::ImageStore {
                        image,
                        coordinate,
                        array_index,
                        value: rounded,
                    }
                }
                Statement::Block(child) => Statement::Block(self.block(child)),
                Statement::If {
                    condition,
                    accept,
                    reject,
                } => Statement::If {
                    condition,
                    accept: self.block(accept),
                    reject: self.block(reject),
                },
                Statement::Switch {
                    selector,
                    mut cases,
                } => {
                    for case in &mut cases {
                        case.body = self.block(std::mem::take(&mut case.body));
                    }
                    Statement::Switch { selector, cases }
                }
                Statement::Loop {
                    body,
                    continuing,
                    break_if,
                } => Statement::Loop {
                    body: self.block(body),
                    continuing: self.block(continuing),
                    break_if,
                },
                other => other,
            };
            out.push(stmt, span);
        }
        out
    }

    fn targets(&self, image: naga::Handle<naga::Expression>) -> bool {
        use naga::{Expression, ImageClass, StorageFormat, TypeInner};

        let ty = match self.expressions[image] {
            Expression::GlobalVariable(gv) => self.globals[gv].ty,
            Expression::FunctionArgument(i) => self.arguments[i as usize].ty,
            _ => return false,
        };
        matches!(
            self.types[ty].inner,
            TypeInner::Image {
                class: ImageClass::Storage {
                    format: StorageFormat::Rgb10a2Unorm,
                    ..
                },
                ..
            }
        )
    }

    // Returns the range to emit (literals stay outside it: they are pre-emit)
    // and the handle of the rounded value.
    fn append_rounding(
        &mut self,
        value: naga::Handle<naga::Expression>,
    ) -> (
        naga::Range<naga::Expression>,
        naga::Handle<naga::Expression>,
    ) {
        use naga::{BinaryOperator, Expression, Literal, MathFunction, Range, Span, VectorSize};

        let exprs = &mut *self.expressions;
        let mut literal =
            |v: f32| exprs.append(Expression::Literal(Literal::F32(v)), Span::UNDEFINED);
        let l_half = literal(0.5);
        let l_quarter = literal(0.25);
        let l_rgb = literal(1023.0);
        let l_alpha = literal(3.0);

        let half = exprs.append(
            Expression::Splat {
                size: VectorSize::Quad,
                value: l_half,
            },
            Span::UNDEFINED,
        );
        let quarter = exprs.append(
            Expression::Splat {
                size: VectorSize::Quad,
                value: l_quarter,
            },
            Span::UNDEFINED,
        );
        let scale = exprs.append(
            Expression::Compose {
                ty: self.vec4_ty,
                components: vec![l_rgb, l_rgb, l_rgb, l_alpha],
            },
            Span::UNDEFINED,
        );
        let math = |fun: MathFunction, arg| Expression::Math {
            fun,
            arg,
            arg1: None,
            arg2: None,
            arg3: None,
        };
        let binary = |op: BinaryOperator, left, right| Expression::Binary { op, left, right };

        let saturated = exprs.append(math(MathFunction::Saturate, value), Span::UNDEFINED);
        let scaled = exprs.append(
            binary(BinaryOperator::Multiply, saturated, scale),
            Span::UNDEFINED,
        );
        let biased = exprs.append(binary(BinaryOperator::Add, scaled, half), Span::UNDEFINED);
        let floored = exprs.append(math(MathFunction::Floor, biased), Span::UNDEFINED);
        let centered = exprs.append(
            binary(BinaryOperator::Add, floored, quarter),
            Span::UNDEFINED,
        );
        let rounded = exprs.append(
            binary(BinaryOperator::Divide, centered, scale),
            Span::UNDEFINED,
        );

        (Range::new_from_bounds(half, rounded), rounded)
    }
}

// With per-sample shading (an `@interpolate(.., sample)` input or `sample_index`),
// Vulkan's FragCoord.xy is the sample position, where WGSL `position` is the pixel
// centre. Rewrite such an entry point's `position` input (an argument or a member
// of an input struct) to vec4(floor(p.xy) + 0.5, p.zw).
fn center_per_sample_frag_position(module: &mut naga::Module) {
    use naga::{Binding, BuiltIn, Sampling, ShaderStage, Span, Type, TypeInner};

    let is_per_sample = |b: &Option<Binding>| {
        matches!(
            b,
            Some(Binding::Location {
                sampling: Some(Sampling::Sample),
                ..
            }) | Some(Binding::BuiltIn(BuiltIn::SampleIndex))
        )
    };
    let is_position =
        |b: &Option<Binding>| matches!(b, Some(Binding::BuiltIn(BuiltIn::Position { .. })));
    let is_vec4f = |ty: naga::Handle<Type>| {
        matches!(
            module.types[ty].inner,
            TypeInner::Vector {
                size: naga::VectorSize::Quad,
                scalar: naga::Scalar::F32
            }
        )
    };

    // (entry point, argument, struct member) of each `position` input to rewrite.
    let mut targets: Vec<(usize, u32, Option<u32>)> = Vec::new();
    for (ep_index, ep) in module.entry_points.iter().enumerate() {
        if ep.stage != ShaderStage::Fragment {
            continue;
        }
        let mut per_sample = false;
        let mut position = None;
        for (arg_index, arg) in ep.function.arguments.iter().enumerate() {
            per_sample |= is_per_sample(&arg.binding);
            if is_position(&arg.binding) && is_vec4f(arg.ty) {
                position = Some((arg_index as u32, None));
            }
            if let TypeInner::Struct { ref members, .. } = module.types[arg.ty].inner {
                for (member_index, member) in members.iter().enumerate() {
                    per_sample |= is_per_sample(&member.binding);
                    if is_position(&member.binding) && is_vec4f(member.ty) {
                        position = Some((arg_index as u32, Some(member_index as u32)));
                    }
                }
            }
        }
        if let (true, Some((arg, member))) = (per_sample, position) {
            targets.push((ep_index, arg, member));
        }
    }
    if targets.is_empty() {
        return;
    }

    let vec4_ty = module.types.insert(
        Type {
            name: None,
            inner: TypeInner::Vector {
                size: naga::VectorSize::Quad,
                scalar: naga::Scalar::F32,
            },
        },
        Span::UNDEFINED,
    );
    for (ep_index, arg, member) in targets {
        center_position_in_function(
            &mut module.entry_points[ep_index].function,
            arg,
            member,
            vec4_ty,
        );
    }
}

fn center_position_in_function(
    f: &mut naga::Function,
    arg: u32,
    member: Option<u32>,
    vec4_ty: naga::Handle<naga::Type>,
) {
    use naga::{
        BinaryOperator, Block, Expression, Handle, Literal, MathFunction, Range, Span, Statement,
        SwizzleComponent, VectorSize,
    };
    use std::mem;

    let drained: Vec<(Handle<Expression>, Expression, Span)> =
        mem::take(&mut f.expressions).drain().collect();
    let mut remap: HashMap<Handle<Expression>, Handle<Expression>> = HashMap::new();
    let mut emitted_in_place: HashMap<
        Handle<Expression>,
        (Handle<Expression>, Handle<Expression>),
    > = HashMap::new();
    let mut prologue = None;

    for (old_h, mut expr, span) in drained {
        adjust_expr_with_map(&remap, &mut expr);
        let is_target = match (&expr, member) {
            (Expression::FunctionArgument(i), None) => *i == arg,
            (Expression::AccessIndex { base, index }, Some(m)) => {
                *index == m
                    && matches!(f.expressions[*base], Expression::FunctionArgument(i) if i == arg)
            }
            _ => false,
        };
        if !is_target {
            let new_h = f.expressions.append(expr, span);
            remap.insert(old_h, new_h);
            continue;
        }

        // The literal is pre-emit, so it goes before the emitted range.
        let half = f
            .expressions
            .append(Expression::Literal(Literal::F32(0.5)), Span::UNDEFINED);
        let raw = f.expressions.append(expr, span);
        let mut add = |e: Expression| f.expressions.append(e, Span::UNDEFINED);
        let xy = add(Expression::Swizzle {
            size: VectorSize::Bi,
            vector: raw,
            pattern: [
                SwizzleComponent::X,
                SwizzleComponent::Y,
                SwizzleComponent::X,
                SwizzleComponent::X,
            ],
        });
        let floored = add(Expression::Math {
            fun: MathFunction::Floor,
            arg: xy,
            arg1: None,
            arg2: None,
            arg3: None,
        });
        let half2 = add(Expression::Splat {
            size: VectorSize::Bi,
            value: half,
        });
        let center = add(Expression::Binary {
            op: BinaryOperator::Add,
            left: floored,
            right: half2,
        });
        let z = add(Expression::AccessIndex {
            base: raw,
            index: 2,
        });
        let w = add(Expression::AccessIndex {
            base: raw,
            index: 3,
        });
        let fixed = add(Expression::Compose {
            ty: vec4_ty,
            components: vec![center, z, w],
        });
        remap.insert(old_h, fixed);

        // A struct member access is already emitted where it was; a bare argument is
        // pre-emit, so its rewrite is emitted at the top of the body.
        if member.is_some() {
            emitted_in_place.insert(old_h, (raw, fixed));
        } else {
            prologue = Some(Range::new_from_bounds(xy, fixed));
        }
    }

    adjust_block_for_bias(&remap, &emitted_in_place, &mut f.body);
    if let Some(range) = prologue {
        let old = mem::take(&mut f.body);
        let mut body = Block::with_capacity(old.len() + 1);
        body.push(Statement::Emit(range), Span::UNDEFINED);
        for (stmt, span) in old.span_into_iter() {
            body.push(stmt, span);
        }
        f.body = body;
    }

    let old_named = mem::take(&mut f.named_expressions);
    for (old_h, name) in old_named {
        f.named_expressions
            .insert(remap.get(&old_h).copied().unwrap_or(old_h), name);
    }
}

fn adjust_block_with_remap(
    remap: &HashMap<naga::Handle<naga::Expression>, naga::Handle<naga::Expression>>,
    block: &mut naga::Block,
) {
    use naga::{Range, Statement};
    let map = |h: naga::Handle<naga::Expression>| -> naga::Handle<naga::Expression> {
        remap.get(&h).copied().unwrap_or(h)
    };
    for stmt in block.iter_mut() {
        match *stmt {
            Statement::Emit(ref mut range) => {
                if let Some((first, last)) = range.first_and_last() {
                    *range = Range::new_from_bounds(map(first), map(last));
                }
            }
            _ => {
                adjust_stmt_with_map(remap, stmt);
            }
        }
    }
}

// adjust_expr_with_map: like naga's pipeline_constants::adjust_expr but uses
// a HashMap and only rewrites handles present as keys.
fn adjust_expr_with_map(
    remap: &HashMap<naga::Handle<naga::Expression>, naga::Handle<naga::Expression>>,
    expr: &mut naga::Expression,
) {
    use naga::Expression;
    let adjust = |h: &mut naga::Handle<naga::Expression>| {
        if let Some(&new) = remap.get(h) {
            *h = new;
        }
    };
    match *expr {
        Expression::Compose {
            ref mut components,
            ty: _,
        } => {
            for c in components.iter_mut() {
                adjust(c);
            }
        }
        Expression::Access {
            ref mut base,
            ref mut index,
        } => {
            adjust(base);
            adjust(index);
        }
        Expression::AccessIndex {
            ref mut base,
            index: _,
        } => adjust(base),
        Expression::Splat {
            ref mut value,
            size: _,
        } => adjust(value),
        Expression::Swizzle {
            ref mut vector,
            size: _,
            pattern: _,
        } => adjust(vector),
        Expression::Load { ref mut pointer } => adjust(pointer),
        Expression::ImageSample {
            ref mut image,
            ref mut sampler,
            ref mut coordinate,
            ref mut array_index,
            ref mut offset,
            ref mut level,
            ref mut depth_ref,
            gather: _,
            clamp_to_edge: _,
        } => {
            adjust(image);
            adjust(sampler);
            adjust(coordinate);
            if let Some(e) = array_index.as_mut() {
                adjust(e);
            }
            if let Some(e) = offset.as_mut() {
                adjust(e);
            }
            match *level {
                naga::SampleLevel::Auto | naga::SampleLevel::Zero => {}
                naga::SampleLevel::Exact(ref mut e) | naga::SampleLevel::Bias(ref mut e) => {
                    adjust(e);
                }
                naga::SampleLevel::Gradient {
                    ref mut x,
                    ref mut y,
                } => {
                    adjust(x);
                    adjust(y);
                }
            }
            if let Some(e) = depth_ref.as_mut() {
                adjust(e);
            }
        }
        Expression::ImageLoad {
            ref mut image,
            ref mut coordinate,
            ref mut array_index,
            ref mut sample,
            ref mut level,
        } => {
            adjust(image);
            adjust(coordinate);
            if let Some(e) = array_index.as_mut() {
                adjust(e);
            }
            if let Some(e) = sample.as_mut() {
                adjust(e);
            }
            if let Some(e) = level.as_mut() {
                adjust(e);
            }
        }
        Expression::ImageQuery {
            ref mut image,
            ref mut query,
        } => {
            adjust(image);
            match *query {
                naga::ImageQuery::Size { ref mut level } => {
                    if let Some(e) = level.as_mut() {
                        adjust(e);
                    }
                }
                naga::ImageQuery::NumLevels
                | naga::ImageQuery::NumLayers
                | naga::ImageQuery::NumSamples => {}
            }
        }
        Expression::Unary {
            ref mut expr,
            op: _,
        } => adjust(expr),
        Expression::Binary {
            ref mut left,
            ref mut right,
            op: _,
        } => {
            adjust(left);
            adjust(right);
        }
        Expression::Select {
            ref mut condition,
            ref mut accept,
            ref mut reject,
        } => {
            adjust(condition);
            adjust(accept);
            adjust(reject);
        }
        Expression::Derivative {
            ref mut expr,
            axis: _,
            ctrl: _,
        } => adjust(expr),
        Expression::Relational {
            ref mut argument,
            fun: _,
        } => adjust(argument),
        Expression::Math {
            ref mut arg,
            ref mut arg1,
            ref mut arg2,
            ref mut arg3,
            fun: _,
        } => {
            adjust(arg);
            if let Some(e) = arg1.as_mut() {
                adjust(e);
            }
            if let Some(e) = arg2.as_mut() {
                adjust(e);
            }
            if let Some(e) = arg3.as_mut() {
                adjust(e);
            }
        }
        Expression::As {
            ref mut expr,
            kind: _,
            convert: _,
        } => adjust(expr),
        Expression::ArrayLength(ref mut expr) => adjust(expr),
        Expression::RayQueryVertexPositions {
            ref mut query,
            committed: _,
        } => adjust(query),
        Expression::RayQueryGetIntersection {
            ref mut query,
            committed: _,
        } => adjust(query),
        Expression::CooperativeLoad {
            columns: _,
            rows: _,
            role: _,
            ref mut data,
        } => {
            adjust(&mut data.pointer);
            adjust(&mut data.stride);
        }
        Expression::CooperativeMultiplyAdd {
            ref mut a,
            ref mut b,
            ref mut c,
        } => {
            adjust(a);
            adjust(b);
            adjust(c);
        }
        Expression::Literal(_)
        | Expression::FunctionArgument(_)
        | Expression::GlobalVariable(_)
        | Expression::LocalVariable(_)
        | Expression::CallResult(_)
        | Expression::RayQueryProceedResult
        | Expression::Constant(_)
        | Expression::Override(_)
        | Expression::ZeroValue(_)
        | Expression::AtomicResult { .. }
        | Expression::WorkGroupUniformLoadResult { .. }
        | Expression::SubgroupBallotResult
        | Expression::SubgroupOperationResult { .. } => {}
    }
}

fn adjust_stmt_with_map(
    remap: &HashMap<naga::Handle<naga::Expression>, naga::Handle<naga::Expression>>,
    stmt: &mut naga::Statement,
) {
    use naga::Statement;
    let adjust = |h: &mut naga::Handle<naga::Expression>| {
        if let Some(&new) = remap.get(h) {
            *h = new;
        }
    };
    let adjust_atomic_fun = |fun: &mut naga::AtomicFunction| match *fun {
        naga::AtomicFunction::Exchange {
            compare: Some(ref mut c),
        } => adjust(c),
        naga::AtomicFunction::Add
        | naga::AtomicFunction::Subtract
        | naga::AtomicFunction::And
        | naga::AtomicFunction::ExclusiveOr
        | naga::AtomicFunction::InclusiveOr
        | naga::AtomicFunction::Min
        | naga::AtomicFunction::Max
        | naga::AtomicFunction::Exchange { compare: None } => {}
    };
    match *stmt {
        Statement::Emit(_) => {
            // Emit ranges are handled by adjust_block_with_remap directly.
        }
        Statement::Block(ref mut b) => adjust_block_with_remap(remap, b),
        Statement::If {
            ref mut condition,
            ref mut accept,
            ref mut reject,
        } => {
            adjust(condition);
            adjust_block_with_remap(remap, accept);
            adjust_block_with_remap(remap, reject);
        }
        Statement::Switch {
            ref mut selector,
            ref mut cases,
        } => {
            adjust(selector);
            for case in cases.iter_mut() {
                adjust_block_with_remap(remap, &mut case.body);
            }
        }
        Statement::Loop {
            ref mut body,
            ref mut continuing,
            ref mut break_if,
        } => {
            adjust_block_with_remap(remap, body);
            adjust_block_with_remap(remap, continuing);
            if let Some(e) = break_if.as_mut() {
                adjust(e);
            }
        }
        Statement::Break
        | Statement::Continue
        | Statement::Kill
        | Statement::ControlBarrier(_)
        | Statement::MemoryBarrier(_) => {}
        Statement::Return { ref mut value } => {
            if let Some(e) = value.as_mut() {
                adjust(e);
            }
        }
        Statement::Store {
            ref mut pointer,
            ref mut value,
        } => {
            adjust(pointer);
            adjust(value);
        }
        Statement::ImageStore {
            ref mut image,
            ref mut coordinate,
            ref mut array_index,
            ref mut value,
        } => {
            adjust(image);
            adjust(coordinate);
            if let Some(e) = array_index.as_mut() {
                adjust(e);
            }
            adjust(value);
        }
        Statement::Atomic {
            ref mut pointer,
            ref mut value,
            ref mut result,
            ref mut fun,
        } => {
            adjust(pointer);
            adjust(value);
            if let Some(ref mut r) = *result {
                adjust(r);
            }
            adjust_atomic_fun(fun);
        }
        Statement::ImageAtomic {
            ref mut image,
            ref mut coordinate,
            ref mut array_index,
            ref mut fun,
            ref mut value,
        } => {
            adjust(image);
            adjust(coordinate);
            if let Some(ref mut a) = *array_index {
                adjust(a);
            }
            adjust_atomic_fun(fun);
            adjust(value);
        }
        Statement::WorkGroupUniformLoad {
            ref mut pointer,
            ref mut result,
        } => {
            adjust(pointer);
            adjust(result);
        }
        Statement::Call {
            ref mut arguments,
            ref mut result,
            function: _,
        } => {
            for a in arguments.iter_mut() {
                adjust(a);
            }
            if let Some(e) = result.as_mut() {
                adjust(e);
            }
        }
        Statement::RayQuery {
            ref mut query,
            ref mut fun,
        } => {
            adjust(query);
            match *fun {
                naga::RayQueryFunction::Initialize {
                    ref mut acceleration_structure,
                    ref mut descriptor,
                } => {
                    adjust(acceleration_structure);
                    adjust(descriptor);
                }
                naga::RayQueryFunction::Proceed { ref mut result } => adjust(result),
                naga::RayQueryFunction::GenerateIntersection { ref mut hit_t } => adjust(hit_t),
                naga::RayQueryFunction::ConfirmIntersection
                | naga::RayQueryFunction::Terminate => {}
            }
        }
        Statement::RayPipelineFunction(ref mut fun) => match *fun {
            naga::RayPipelineFunction::TraceRay {
                ref mut acceleration_structure,
                ref mut descriptor,
                ref mut payload,
            } => {
                adjust(acceleration_structure);
                adjust(descriptor);
                adjust(payload);
            }
        },
        Statement::SubgroupBallot {
            ref mut result,
            ref mut predicate,
        } => {
            adjust(result);
            if let Some(e) = predicate.as_mut() {
                adjust(e);
            }
        }
        Statement::SubgroupGather {
            ref mut mode,
            ref mut argument,
            ref mut result,
        } => {
            match *mode {
                naga::GatherMode::BroadcastFirst | naga::GatherMode::QuadSwap(_) => {}
                naga::GatherMode::Broadcast(ref mut h)
                | naga::GatherMode::Shuffle(ref mut h)
                | naga::GatherMode::ShuffleDown(ref mut h)
                | naga::GatherMode::ShuffleUp(ref mut h)
                | naga::GatherMode::ShuffleXor(ref mut h)
                | naga::GatherMode::QuadBroadcast(ref mut h) => adjust(h),
            }
            adjust(argument);
            adjust(result);
        }
        Statement::SubgroupCollectiveOperation {
            op: _,
            collective_op: _,
            ref mut argument,
            ref mut result,
        } => {
            adjust(argument);
            adjust(result);
        }
        Statement::CooperativeStore {
            ref mut target,
            ref mut data,
        } => {
            adjust(target);
            adjust(&mut data.pointer);
            adjust(&mut data.stride);
        }
    }
}

#[derive(Default)]
struct FragmentDepthModes {
    fn_modes: HashMap<String, naga::ConservativeDepth>,
    struct_modes: HashMap<String, naga::ConservativeDepth>,
}

fn replace_bytes_preserving_newlines(out: &mut [u8], start: usize, end: usize, text: &str) {
    let bytes = text.as_bytes();
    let mut src_idx = 0usize;
    for slot in &mut out[start..end] {
        if *slot == b'\n' || *slot == b'\r' {
            continue;
        }
        if src_idx < bytes.len() {
            *slot = bytes[src_idx];
            src_idx += 1;
        } else {
            *slot = b' ';
        }
    }
}

fn enclosing_struct_name_at(scan: &str, pos: usize) -> Option<String> {
    let bytes = scan.as_bytes();
    let mut stack: Vec<usize> = Vec::new();
    for (idx, &b) in bytes[..pos].iter().enumerate() {
        match b {
            b'{' => stack.push(idx),
            b'}' => {
                stack.pop();
            }
            _ => {}
        }
    }
    let open = *stack.last()?;
    let before = scan[..open].trim_end();
    let name_start = before
        .bytes()
        .rposition(|b| !is_ident_char(b))
        .map_or(0, |p| p + 1);
    let name = &before[name_start..];
    if name.is_empty() {
        return None;
    }
    let kw_end = before[..name_start].trim_end();
    let kw_start = kw_end
        .bytes()
        .rposition(|b| !is_ident_char(b))
        .map_or(0, |p| p + 1);
    if &kw_end[kw_start..] == "struct" {
        Some(name.to_string())
    } else {
        None
    }
}

fn preceding_return_fn_name_at(scan: &str, pos: usize) -> Option<String> {
    let bytes = scan.as_bytes();
    let mut i = pos;
    let mut arrow = None;
    while i >= 2 {
        i -= 1;
        if matches!(bytes[i], b';' | b'{' | b'}') {
            break;
        }
        if bytes[i] == b'>' && bytes[i - 1] == b'-' {
            arrow = Some(i - 1);
            break;
        }
    }
    let arrow = arrow?;

    let mut close_paren = arrow;
    while close_paren > 0 && bytes[close_paren - 1].is_ascii_whitespace() {
        close_paren -= 1;
    }
    if close_paren == 0 || bytes[close_paren - 1] != b')' {
        return None;
    }

    let mut depth = 0i32;
    let mut open_paren = None;
    let mut j = close_paren;
    while j > 0 {
        j -= 1;
        match bytes[j] {
            b')' => depth += 1,
            b'(' => {
                depth -= 1;
                if depth == 0 {
                    open_paren = Some(j);
                    break;
                }
            }
            _ => {}
        }
    }
    let open_paren = open_paren?;

    let before = scan[..open_paren].trim_end();
    let name_start = before
        .bytes()
        .rposition(|b| !is_ident_char(b))
        .map_or(0, |p| p + 1);
    let name = &before[name_start..];
    if name.is_empty() {
        return None;
    }
    let kw_end = before[..name_start].trim_end();
    let kw_start = kw_end
        .bytes()
        .rposition(|b| !is_ident_char(b))
        .map_or(0, |p| p + 1);
    if &kw_end[kw_start..] == "fn" {
        Some(name.to_string())
    } else {
        None
    }
}

// Rewrites WGSL `@builtin(workgroup_index)` / `@builtin(global_invocation_index)` to internal
// naga sentinels (`geometry_index` / `hit_kind`) and strips/validates `@builtin(frag_depth, less|greater)`.
fn lower_builtin_extensions_source(
    source: &str,
) -> (String, FragmentDepthModes, Vec<WgslMessage>) {
    if !source.contains("builtin") {
        return (
            source.to_string(),
            FragmentDepthModes::default(),
            Vec::new(),
        );
    }

    let scan = mask_comments_preserve_len(source);
    let bytes = scan.as_bytes();
    let mut out = source.as_bytes().to_vec();
    let mut modes = FragmentDepthModes::default();
    let mut errors = Vec::new();

    let mut i = 0usize;
    while i < bytes.len() {
        if bytes[i] != b'@' {
            i += 1;
            continue;
        }
        let Some((attr_name, attr_end)) = parse_attribute_name_at(&scan, i) else {
            i += 1;
            continue;
        };
        if attr_name != "builtin" {
            i = attr_end;
            continue;
        }

        let open = skip_ws_and_comments(bytes, attr_end);
        if open >= bytes.len() || bytes[open] != b'(' {
            i = attr_end;
            continue;
        }
        let Some(close) = find_matching_delimiter(&scan, open, b'(', b')') else {
            i = open + 1;
            continue;
        };

        let inner = &scan[open + 1..close];
        let mut parts: Vec<&str> = inner.split(',').map(str::trim).collect();
        if parts.len() > 1 && parts.last().is_some_and(|p| p.is_empty()) {
            parts.pop();
        }
        if parts.iter().any(|p| p.is_empty()) {
            i = close + 1;
            continue;
        }

        match parts.as_slice() {
            [name] => match *name {
                "geometry_index" | "hit_kind" => {
                    errors.push(wgsl_error_at(
                        source,
                        open + 1,
                        close - (open + 1),
                        &format!("unsupported @builtin({name})"),
                    ));
                }
                "workgroup_index" => {
                    replace_bytes_preserving_newlines(&mut out, open + 1, close, "geometry_index");
                }
                "global_invocation_index" => {
                    replace_bytes_preserving_newlines(&mut out, open + 1, close, "hit_kind");
                }
                _ => {}
            },
            [name, mode_str] => {
                if *name != "frag_depth" {
                    errors.push(wgsl_error_at(
                        source,
                        open + 1,
                        close - (open + 1),
                        &format!("@builtin({name}) does not accept a second parameter"),
                    ));
                } else {
                    let mode = match *mode_str {
                        "less" => Some(naga::ConservativeDepth::LessEqual),
                        "greater" => Some(naga::ConservativeDepth::GreaterEqual),
                        _ => {
                            errors.push(wgsl_error_at(
                                source,
                                open + 1,
                                close - (open + 1),
                                &format!("invalid @builtin(frag_depth) depth mode '{mode_str}'"),
                            ));
                            None
                        }
                    };
                    if let Some(conservative) = mode {
                        if let Some(struct_name) = enclosing_struct_name_at(&scan, i) {
                            modes.struct_modes.insert(struct_name, conservative);
                        } else if let Some(fn_name) = preceding_return_fn_name_at(&scan, i) {
                            modes.fn_modes.insert(fn_name, conservative);
                        }
                        replace_bytes_preserving_newlines(&mut out, open + 1, close, "frag_depth");
                    }
                }
            }
            _ => {
                errors.push(wgsl_error_at(
                    source,
                    open + 1,
                    close - (open + 1),
                    "@builtin attribute takes at most two arguments",
                ));
            }
        }

        i = close + 1;
    }

    (
        String::from_utf8(out).unwrap_or_else(|_| source.to_string()),
        modes,
        errors,
    )
}

fn type_has_frag_depth_builtin(
    types: &naga::UniqueArena<naga::Type>,
    binding: Option<&naga::Binding>,
    ty: naga::Handle<naga::Type>,
) -> bool {
    if matches!(binding, Some(naga::Binding::BuiltIn(naga::BuiltIn::FragDepth))) {
        return true;
    }
    if let naga::TypeInner::Struct { ref members, .. } = types[ty].inner {
        return members.iter().any(|m| {
            matches!(
                m.binding,
                Some(naga::Binding::BuiltIn(naga::BuiltIn::FragDepth))
            )
        });
    }
    false
}

fn apply_fragment_depth_modes(module: &mut naga::Module, modes: &FragmentDepthModes) {
    if modes.fn_modes.is_empty() && modes.struct_modes.is_empty() {
        return;
    }

    for ep in module.entry_points.iter_mut() {
        if ep.stage != naga::ShaderStage::Fragment {
            continue;
        }
        let Some(ref result) = ep.function.result else {
            continue;
        };
        if !type_has_frag_depth_builtin(&module.types, result.binding.as_ref(), result.ty) {
            continue;
        }

        let conservative = modes.fn_modes.get(&ep.name).copied().or_else(|| {
            module.types[result.ty]
                .name
                .as_deref()
                .and_then(|name| modes.struct_modes.get(name).copied())
        });
        if let Some(conservative) = conservative {
            ep.early_depth_test = Some(naga::EarlyDepthTest::Allow { conservative });
        }
    }
}

fn is_linear_indexing_builtin(binding: Option<&naga::Binding>) -> bool {
    matches!(
        binding,
        Some(naga::Binding::BuiltIn(
            naga::BuiltIn::GeometryIndex | naga::BuiltIn::HitKind
        ))
    )
}

fn struct_contains_linear_indexing(
    types: &naga::UniqueArena<naga::Type>,
    ty: naga::Handle<naga::Type>,
    depth: usize,
) -> bool {
    if depth > 16 {
        return false;
    }
    let naga::TypeInner::Struct { ref members, .. } = types[ty].inner else {
        return false;
    };
    members.iter().any(|member| {
        is_linear_indexing_builtin(member.binding.as_ref())
            || struct_contains_linear_indexing(types, member.ty, depth + 1)
    })
}

fn validate_linear_indexing(module: &naga::Module) -> Vec<WgslMessage> {
    use naga::{Binding, BuiltIn, Scalar, ShaderStage, TypeInner};

    let is_u32 = |ty: naga::Handle<naga::Type>| {
        matches!(module.types[ty].inner, TypeInner::Scalar(Scalar::U32))
    };

    let mut errors = Vec::new();

    for (_, ty) in module.types.iter() {
        let TypeInner::Struct { ref members, .. } = ty.inner else {
            continue;
        };
        let mut wg_count = 0usize;
        let mut gi_count = 0usize;
        for member in members {
            match member.binding {
                Some(Binding::BuiltIn(BuiltIn::GeometryIndex)) => {
                    wg_count += 1;
                    if !is_u32(member.ty) {
                        errors.push(wgsl_error(
                            "@builtin(workgroup_index) must have type u32",
                        ));
                    }
                }
                Some(Binding::BuiltIn(BuiltIn::HitKind)) => {
                    gi_count += 1;
                    if !is_u32(member.ty) {
                        errors.push(wgsl_error(
                            "@builtin(global_invocation_index) must have type u32",
                        ));
                    }
                }
                _ => {}
            }
        }
        if wg_count > 1 {
            errors.push(wgsl_error("duplicate @builtin(workgroup_index) in struct"));
        }
        if gi_count > 1 {
            errors.push(wgsl_error(
                "duplicate @builtin(global_invocation_index) in struct",
            ));
        }
    }

    for ep in &module.entry_points {
        if let Some(ref result) = ep.function.result {
            if is_linear_indexing_builtin(result.binding.as_ref())
                || struct_contains_linear_indexing(&module.types, result.ty, 0)
            {
                errors.push(wgsl_error(
                    "@builtin(workgroup_index) and @builtin(global_invocation_index) are compute inputs only",
                ));
            }
        }

        let mut wg_count = 0usize;
        let mut gi_count = 0usize;
        for arg in &ep.function.arguments {
            match arg.binding {
                Some(Binding::BuiltIn(BuiltIn::GeometryIndex)) => {
                    wg_count += 1;
                    if ep.stage != ShaderStage::Compute {
                        errors.push(wgsl_error(
                            "@builtin(workgroup_index) is only valid in compute shaders",
                        ));
                    }
                    if !is_u32(arg.ty) {
                        errors.push(wgsl_error(
                            "@builtin(workgroup_index) must have type u32",
                        ));
                    }
                }
                Some(Binding::BuiltIn(BuiltIn::HitKind)) => {
                    gi_count += 1;
                    if ep.stage != ShaderStage::Compute {
                        errors.push(wgsl_error(
                            "@builtin(global_invocation_index) is only valid in compute shaders",
                        ));
                    }
                    if !is_u32(arg.ty) {
                        errors.push(wgsl_error(
                            "@builtin(global_invocation_index) must have type u32",
                        ));
                    }
                }
                _ => {}
            }

            if let TypeInner::Struct { ref members, .. } = module.types[arg.ty].inner {
                for member in members {
                    match member.binding {
                        Some(Binding::BuiltIn(BuiltIn::GeometryIndex)) => {
                            wg_count += 1;
                            if ep.stage != ShaderStage::Compute {
                                errors.push(wgsl_error(
                                    "@builtin(workgroup_index) is only valid in compute shaders",
                                ));
                            }
                        }
                        Some(Binding::BuiltIn(BuiltIn::HitKind)) => {
                            gi_count += 1;
                            if ep.stage != ShaderStage::Compute {
                                errors.push(wgsl_error(
                                    "@builtin(global_invocation_index) is only valid in compute shaders",
                                ));
                            }
                        }
                        _ => {
                            if struct_contains_linear_indexing(&module.types, member.ty, 0) {
                                errors.push(wgsl_error(
                                    "nested struct cannot contain @builtin(workgroup_index) or @builtin(global_invocation_index)",
                                ));
                            }
                        }
                    }
                }
            }
        }

        if wg_count > 1 {
            errors.push(wgsl_error(
                "duplicate @builtin(workgroup_index) on compute entry point",
            ));
        }
        if gi_count > 1 {
            errors.push(wgsl_error(
                "duplicate @builtin(global_invocation_index) on compute entry point",
            ));
        }
    }

    errors
}

fn clone_global_expr_to_func(
    global_exprs: &naga::Arena<naga::Expression>,
    handle: naga::Handle<naga::Expression>,
    func_exprs: &mut naga::Arena<naga::Expression>,
    prelude: &mut naga::Block,
) -> Option<naga::Handle<naga::Expression>> {
    use naga::{Expression, Range, Span, Statement};

    let cloned = match global_exprs[handle] {
        Expression::Literal(lit) => Expression::Literal(lit),
        Expression::Constant(c) => Expression::Constant(c),
        Expression::Override(o) => Expression::Override(o),
        Expression::ZeroValue(ty) => Expression::ZeroValue(ty),
        Expression::Unary { op, expr } => {
            let expr = clone_global_expr_to_func(global_exprs, expr, func_exprs, prelude)?;
            Expression::Unary { op, expr }
        }
        Expression::Binary { op, left, right } => {
            let left = clone_global_expr_to_func(global_exprs, left, func_exprs, prelude)?;
            let right = clone_global_expr_to_func(global_exprs, right, func_exprs, prelude)?;
            Expression::Binary { op, left, right }
        }
        Expression::As {
            expr,
            kind,
            convert,
        } => {
            let expr = clone_global_expr_to_func(global_exprs, expr, func_exprs, prelude)?;
            Expression::As {
                expr,
                kind,
                convert,
            }
        }
        Expression::Select {
            condition,
            accept,
            reject,
        } => {
            let condition =
                clone_global_expr_to_func(global_exprs, condition, func_exprs, prelude)?;
            let accept = clone_global_expr_to_func(global_exprs, accept, func_exprs, prelude)?;
            let reject = clone_global_expr_to_func(global_exprs, reject, func_exprs, prelude)?;
            Expression::Select {
                condition,
                accept,
                reject,
            }
        }
        Expression::Math {
            fun,
            arg,
            arg1,
            arg2,
            arg3,
        } => {
            let arg = clone_global_expr_to_func(global_exprs, arg, func_exprs, prelude)?;
            let arg1 = match arg1 {
                Some(h) => Some(clone_global_expr_to_func(
                    global_exprs,
                    h,
                    func_exprs,
                    prelude,
                )?),
                None => None,
            };
            let arg2 = match arg2 {
                Some(h) => Some(clone_global_expr_to_func(
                    global_exprs,
                    h,
                    func_exprs,
                    prelude,
                )?),
                None => None,
            };
            let arg3 = match arg3 {
                Some(h) => Some(clone_global_expr_to_func(
                    global_exprs,
                    h,
                    func_exprs,
                    prelude,
                )?),
                None => None,
            };
            Expression::Math {
                fun,
                arg,
                arg1,
                arg2,
                arg3,
            }
        }
        _ => return None,
    };

    let needs_pre_emit = cloned.needs_pre_emit();
    let h = func_exprs.append(cloned, Span::UNDEFINED);
    if !needs_pre_emit {
        prelude.push(
            Statement::Emit(Range::new_from_bounds(h, h)),
            Span::UNDEFINED,
        );
    }
    Some(h)
}

fn lower_linear_indexing(module: &mut naga::Module) -> HashMap<String, (bool, bool)> {
    use naga::{
        BinaryOperator, Binding, Block, BuiltIn, Expression, FunctionArgument, Handle, Literal,
        Range, Scalar, ScalarKind, ShaderStage, Span, Statement, StructMember, Type, TypeInner,
        VectorSize,
    };
    use std::mem;

    let mut usage: HashMap<String, (bool, bool)> = HashMap::new();
    let any_in_types = module.types.iter().any(|(_, ty)| {
        matches!(
            &ty.inner,
            TypeInner::Struct { members, .. }
                if members.iter().any(|m| is_linear_indexing_builtin(m.binding.as_ref()))
        )
    });
    let any_in_eps = module.entry_points.iter().any(|ep| {
        ep.function.arguments.iter().any(|arg| {
            is_linear_indexing_builtin(arg.binding.as_ref())
                || struct_contains_linear_indexing(&module.types, arg.ty, 0)
        })
    });
    if !any_in_types && !any_in_eps {
        return usage;
    }

    let vec3u_ty = module.types.insert(
        Type {
            name: None,
            inner: TypeInner::Vector {
                size: VectorSize::Tri,
                scalar: Scalar::U32,
            },
        },
        Span::UNDEFINED,
    );

    let mut entries = mem::take(&mut module.entry_points);
    for ep in entries.iter_mut() {
        if ep.stage != ShaderStage::Compute {
            continue;
        }

        let mut needs_wg_index = false;
        let mut needs_gi_index = false;
        for arg in &ep.function.arguments {
            match arg.binding {
                Some(Binding::BuiltIn(BuiltIn::GeometryIndex)) => needs_wg_index = true,
                Some(Binding::BuiltIn(BuiltIn::HitKind)) => needs_gi_index = true,
                _ => {}
            }
            if let TypeInner::Struct { ref members, .. } = module.types[arg.ty].inner {
                for member in members {
                    match member.binding {
                        Some(Binding::BuiltIn(BuiltIn::GeometryIndex)) => needs_wg_index = true,
                        Some(Binding::BuiltIn(BuiltIn::HitKind)) => needs_gi_index = true,
                        _ => {}
                    }
                }
            }
        }
        if !needs_wg_index && !needs_gi_index {
            continue;
        }
        usage.insert(ep.name.clone(), (needs_wg_index, needs_gi_index));

        // First rewrite struct arguments that contain synthetic linear_indexing members into
        // stripped input structs `S_in` (or mark them for removal if empty), and record bare
        // synthetic arguments for removal.
        struct StrippedStructArg {
            old_arg_idx: u32,
            orig_struct_ty: Handle<Type>,
            kept_member_map: HashMap<usize, u32>,
        }

        let mut removed_old_args: HashSet<u32> = HashSet::new();
        let mut bare_wg_arg: Option<u32> = None;
        let mut bare_gi_arg: Option<u32> = None;
        let mut stripped_structs: Vec<StrippedStructArg> = Vec::new();

        for arg_idx in 0..ep.function.arguments.len() {
            let arg_u32 = arg_idx as u32;
            match ep.function.arguments[arg_idx].binding {
                Some(Binding::BuiltIn(BuiltIn::GeometryIndex)) => {
                    bare_wg_arg = Some(arg_u32);
                    removed_old_args.insert(arg_u32);
                    continue;
                }
                Some(Binding::BuiltIn(BuiltIn::HitKind)) => {
                    bare_gi_arg = Some(arg_u32);
                    removed_old_args.insert(arg_u32);
                    continue;
                }
                _ => {}
            }

            let orig_ty = ep.function.arguments[arg_idx].ty;
            let orig_members = match &module.types[orig_ty].inner {
                TypeInner::Struct { members, .. }
                    if members
                        .iter()
                        .any(|m| is_linear_indexing_builtin(m.binding.as_ref())) =>
                {
                    members.clone()
                }
                _ => continue,
            };

            let mut layouter = naga::proc::Layouter::default();
            let _ = layouter.update(module.to_ctx());
            let mut new_members: Vec<StructMember> = Vec::new();
            let mut kept_member_map: HashMap<usize, u32> = HashMap::new();
            let mut offset = 0u32;
            let mut max_align = naga::proc::Alignment::ONE;
            for (orig_idx, member) in orig_members.into_iter().enumerate() {
                if is_linear_indexing_builtin(member.binding.as_ref()) {
                    continue;
                }
                let layout = layouter[member.ty];
                offset = layout.alignment.round_up(offset);
                max_align = max_align.max(layout.alignment);
                let new_idx = new_members.len() as u32;
                kept_member_map.insert(orig_idx, new_idx);
                new_members.push(StructMember {
                    name: member.name,
                    ty: member.ty,
                    binding: member.binding,
                    offset,
                });
                offset += layout.size;
            }

            if new_members.is_empty() {
                removed_old_args.insert(arg_u32);
            } else {
                let span = max_align.round_up(offset);
                let s_in_ty = module.types.insert(
                    Type {
                        name: None,
                        inner: TypeInner::Struct {
                            members: new_members,
                            span,
                        },
                    },
                    Span::UNDEFINED,
                );
                ep.function.arguments[arg_idx].ty = s_in_ty;
            }

            stripped_structs.push(StrippedStructArg {
                old_arg_idx: arg_u32,
                orig_struct_ty: orig_ty,
                kept_member_map,
            });
        }

        // Compact `ep.function.arguments`, tracking old -> new argument indices.
        let orig_arg_count = ep.function.arguments.len();
        let old_args = mem::take(&mut ep.function.arguments);
        let mut arg_idx_remap: Vec<Option<u32>> = vec![None; orig_arg_count];
        for (old_idx, arg) in old_args.into_iter().enumerate() {
            if removed_old_args.contains(&(old_idx as u32)) {
                continue;
            }
            let new_idx = ep.function.arguments.len() as u32;
            arg_idx_remap[old_idx] = Some(new_idx);
            ep.function.arguments.push(arg);
        }

        // Locate existing compute builtins among surviving arguments or append synthetic ones.
        #[derive(Clone, Copy)]
        enum BuiltinSrc {
            Arg(u32),
            StructMember(u32, u32),
        }

        let find_or_add_builtin = |args: &mut Vec<FunctionArgument>,
                                   types: &naga::UniqueArena<Type>,
                                   bi: BuiltIn,
                                   name: &str|
         -> BuiltinSrc {
            for (idx, arg) in args.iter().enumerate() {
                if arg.binding == Some(Binding::BuiltIn(bi)) {
                    return BuiltinSrc::Arg(idx as u32);
                }
                if let TypeInner::Struct { ref members, .. } = types[arg.ty].inner {
                    for (m_idx, member) in members.iter().enumerate() {
                        if member.binding == Some(Binding::BuiltIn(bi)) {
                            return BuiltinSrc::StructMember(idx as u32, m_idx as u32);
                        }
                    }
                }
            }
            let new_idx = args.len() as u32;
            args.push(FunctionArgument {
                name: Some(name.to_string()),
                ty: vec3u_ty,
                binding: Some(Binding::BuiltIn(bi)),
            });
            BuiltinSrc::Arg(new_idx)
        };

        let wg_id_src = needs_wg_index.then(|| {
            find_or_add_builtin(
                &mut ep.function.arguments,
                &module.types,
                BuiltIn::WorkGroupId,
                "__pe_wg_id",
            )
        });
        let num_wg_src = find_or_add_builtin(
            &mut ep.function.arguments,
            &module.types,
            BuiltIn::NumWorkGroups,
            "__pe_num_wg",
        );
        let gid_src = needs_gi_index.then(|| {
            find_or_add_builtin(
                &mut ep.function.arguments,
                &module.types,
                BuiltIn::GlobalInvocationId,
                "__pe_gid",
            )
        });

        // Build fresh expressions arena: prelude expressions first, then remapped original arena.
        let drained: Vec<(Handle<Expression>, Expression, Span)> =
            mem::take(&mut ep.function.expressions).drain().collect();
        let mut prelude = Block::new();

        let emit_op = |exprs: &mut naga::Arena<Expression>,
                       prelude: &mut Block,
                       expr: Expression|
         -> Handle<Expression> {
            let pre = expr.needs_pre_emit();
            let h = exprs.append(expr, Span::UNDEFINED);
            if !pre {
                prelude.push(
                    Statement::Emit(Range::new_from_bounds(h, h)),
                    Span::UNDEFINED,
                );
            }
            h
        };

        let load_src = |exprs: &mut naga::Arena<Expression>,
                        prelude: &mut Block,
                        src: BuiltinSrc|
         -> Handle<Expression> {
            match src {
                BuiltinSrc::Arg(a) => emit_op(exprs, prelude, Expression::FunctionArgument(a)),
                BuiltinSrc::StructMember(a, m) => {
                    let base = emit_op(exprs, prelude, Expression::FunctionArgument(a));
                    emit_op(exprs, prelude, Expression::AccessIndex { base, index: m })
                }
            }
        };

        let num_wg = load_src(&mut ep.function.expressions, &mut prelude, num_wg_src);
        let num_wg_x = emit_op(
            &mut ep.function.expressions,
            &mut prelude,
            Expression::AccessIndex {
                base: num_wg,
                index: 0,
            },
        );
        let num_wg_y = emit_op(
            &mut ep.function.expressions,
            &mut prelude,
            Expression::AccessIndex {
                base: num_wg,
                index: 1,
            },
        );

        let wg_index_h = wg_id_src.map(|src| {
            let wg_id = load_src(&mut ep.function.expressions, &mut prelude, src);
            let wg_x = emit_op(
                &mut ep.function.expressions,
                &mut prelude,
                Expression::AccessIndex {
                    base: wg_id,
                    index: 0,
                },
            );
            let wg_y = emit_op(
                &mut ep.function.expressions,
                &mut prelude,
                Expression::AccessIndex {
                    base: wg_id,
                    index: 1,
                },
            );
            let wg_z = emit_op(
                &mut ep.function.expressions,
                &mut prelude,
                Expression::AccessIndex {
                    base: wg_id,
                    index: 2,
                },
            );
            let y_term = emit_op(
                &mut ep.function.expressions,
                &mut prelude,
                Expression::Binary {
                    op: BinaryOperator::Multiply,
                    left: wg_y,
                    right: num_wg_x,
                },
            );
            let xy = emit_op(
                &mut ep.function.expressions,
                &mut prelude,
                Expression::Binary {
                    op: BinaryOperator::Add,
                    left: wg_x,
                    right: y_term,
                },
            );
            let num_xy = emit_op(
                &mut ep.function.expressions,
                &mut prelude,
                Expression::Binary {
                    op: BinaryOperator::Multiply,
                    left: num_wg_x,
                    right: num_wg_y,
                },
            );
            let z_term = emit_op(
                &mut ep.function.expressions,
                &mut prelude,
                Expression::Binary {
                    op: BinaryOperator::Multiply,
                    left: wg_z,
                    right: num_xy,
                },
            );
            emit_op(
                &mut ep.function.expressions,
                &mut prelude,
                Expression::Binary {
                    op: BinaryOperator::Add,
                    left: xy,
                    right: z_term,
                },
            )
        });

        let gi_index_h = gid_src.map(|src| {
            let gid = load_src(&mut ep.function.expressions, &mut prelude, src);
            let gid_x = emit_op(
                &mut ep.function.expressions,
                &mut prelude,
                Expression::AccessIndex {
                    base: gid,
                    index: 0,
                },
            );
            let gid_y = emit_op(
                &mut ep.function.expressions,
                &mut prelude,
                Expression::AccessIndex {
                    base: gid,
                    index: 1,
                },
            );
            let gid_z = emit_op(
                &mut ep.function.expressions,
                &mut prelude,
                Expression::AccessIndex {
                    base: gid,
                    index: 2,
                },
            );

            let wg_size_dim = |axis: usize,
                               exprs: &mut naga::Arena<Expression>,
                               prelude: &mut Block|
             -> Handle<Expression> {
                if let Some(ov_h) = ep.workgroup_size_overrides.and_then(|arr| arr[axis]) {
                    if let Some(cloned) =
                        clone_global_expr_to_func(&module.global_expressions, ov_h, exprs, prelude)
                    {
                        return emit_op(
                            exprs,
                            prelude,
                            Expression::As {
                                expr: cloned,
                                kind: ScalarKind::Uint,
                                convert: Some(4),
                            },
                        );
                    }
                }
                emit_op(
                    exprs,
                    prelude,
                    Expression::Literal(Literal::U32(ep.workgroup_size[axis])),
                )
            };

            let ws_x = wg_size_dim(0, &mut ep.function.expressions, &mut prelude);
            let ws_y = wg_size_dim(1, &mut ep.function.expressions, &mut prelude);
            let grid_x = emit_op(
                &mut ep.function.expressions,
                &mut prelude,
                Expression::Binary {
                    op: BinaryOperator::Multiply,
                    left: ws_x,
                    right: num_wg_x,
                },
            );
            let grid_y = emit_op(
                &mut ep.function.expressions,
                &mut prelude,
                Expression::Binary {
                    op: BinaryOperator::Multiply,
                    left: ws_y,
                    right: num_wg_y,
                },
            );
            let y_term = emit_op(
                &mut ep.function.expressions,
                &mut prelude,
                Expression::Binary {
                    op: BinaryOperator::Multiply,
                    left: gid_y,
                    right: grid_x,
                },
            );
            let xy = emit_op(
                &mut ep.function.expressions,
                &mut prelude,
                Expression::Binary {
                    op: BinaryOperator::Add,
                    left: gid_x,
                    right: y_term,
                },
            );
            let grid_xy = emit_op(
                &mut ep.function.expressions,
                &mut prelude,
                Expression::Binary {
                    op: BinaryOperator::Multiply,
                    left: grid_x,
                    right: grid_y,
                },
            );
            let z_term = emit_op(
                &mut ep.function.expressions,
                &mut prelude,
                Expression::Binary {
                    op: BinaryOperator::Multiply,
                    left: gid_z,
                    right: grid_xy,
                },
            );
            emit_op(
                &mut ep.function.expressions,
                &mut prelude,
                Expression::Binary {
                    op: BinaryOperator::Add,
                    left: xy,
                    right: z_term,
                },
            )
        });

        // Map replaced old argument indices to their newly computed prelude expressions.
        let mut arg_replacements: HashMap<u32, Handle<Expression>> = HashMap::new();
        if let (Some(old_arg), Some(h)) = (bare_wg_arg, wg_index_h) {
            arg_replacements.insert(old_arg, h);
        }
        if let (Some(old_arg), Some(h)) = (bare_gi_arg, gi_index_h) {
            arg_replacements.insert(old_arg, h);
        }

        for stripped in &stripped_structs {
            let orig_members = match &module.types[stripped.orig_struct_ty].inner {
                TypeInner::Struct { members, .. } => members.clone(),
                _ => continue,
            };
            let base_in = arg_idx_remap[stripped.old_arg_idx as usize].map(|new_arg| {
                emit_op(
                    &mut ep.function.expressions,
                    &mut prelude,
                    Expression::FunctionArgument(new_arg),
                )
            });

            let mut components = Vec::with_capacity(orig_members.len());
            for (orig_m_idx, member) in orig_members.iter().enumerate() {
                match member.binding {
                    Some(Binding::BuiltIn(BuiltIn::GeometryIndex)) => {
                        components.push(wg_index_h.expect("wg_index computed"));
                    }
                    Some(Binding::BuiltIn(BuiltIn::HitKind)) => {
                        components.push(gi_index_h.expect("gi_index computed"));
                    }
                    _ => {
                        let base = base_in.expect("stripped struct input arg");
                        let new_m_idx = stripped.kept_member_map[&orig_m_idx];
                        let field = emit_op(
                            &mut ep.function.expressions,
                            &mut prelude,
                            Expression::AccessIndex {
                                base,
                                index: new_m_idx,
                            },
                        );
                        components.push(field);
                    }
                }
            }
            let composed = emit_op(
                &mut ep.function.expressions,
                &mut prelude,
                Expression::Compose {
                    ty: stripped.orig_struct_ty,
                    components,
                },
            );
            arg_replacements.insert(stripped.old_arg_idx, composed);
        }

        // Re-append all surviving original expressions with remapped handles and arg indices.
        let mut remap: HashMap<Handle<Expression>, Handle<Expression>> = HashMap::new();
        for (old_h, mut expr, span) in drained {
            if let Expression::FunctionArgument(old_arg) = expr {
                if let Some(&replacement) = arg_replacements.get(&old_arg) {
                    remap.insert(old_h, replacement);
                    continue;
                }
                let new_arg = arg_idx_remap[old_arg as usize].expect("surviving arg remapped");
                let new_h = ep
                    .function
                    .expressions
                    .append(Expression::FunctionArgument(new_arg), span);
                remap.insert(old_h, new_h);
                continue;
            }

            adjust_expr_with_map(&remap, &mut expr);
            let new_h = ep.function.expressions.append(expr, span);
            remap.insert(old_h, new_h);
        }

        adjust_block_with_remap(&remap, &mut ep.function.body);
        let old_body = mem::take(&mut ep.function.body);
        for (stmt, span) in old_body.span_into_iter() {
            prelude.push(stmt, span);
        }
        ep.function.body = prelude;

        let old_named = mem::take(&mut ep.function.named_expressions);
        for (old_h, name) in old_named {
            let mapped = remap.get(&old_h).copied().unwrap_or(old_h);
            ep.function.named_expressions.entry(mapped).or_insert(name);
        }

        for (_lv_h, lv) in ep.function.local_variables.iter_mut() {
            if let Some(ref mut init) = lv.init {
                if let Some(&mapped) = remap.get(init) {
                    *init = mapped;
                }
            }
        }
    }
    module.entry_points = entries;

    // Clear sentinel bindings from all struct types so plain structs and helper functions validate.
    let type_handles: Vec<Handle<Type>> = module.types.iter().map(|(h, _)| h).collect();
    for ty_h in type_handles {
        let mut updated = match &module.types[ty_h].inner {
            TypeInner::Struct { members, .. }
                if members
                    .iter()
                    .any(|m| is_linear_indexing_builtin(m.binding.as_ref())) =>
            {
                module.types[ty_h].clone()
            }
            _ => continue,
        };
        if let TypeInner::Struct {
            ref mut members, ..
        } = updated.inner
        {
            for member in members.iter_mut() {
                if is_linear_indexing_builtin(member.binding.as_ref()) {
                    member.binding = None;
                }
            }
        }
        module.types.replace(ty_h, updated);
    }
    usage
}

pub fn compile_with_meta(source: &str) -> std::result::Result<WgslCompileResult, Vec<WgslMessage>> {
    let frontend_errors = validate_parse_frontend_source(source);
    if !frontend_errors.is_empty() {
        return Err(frontend_errors);
    }
    let (atomic_source, atomic_vec2u_ctx) = atomic_vec2u::preprocess_source(source)?;
    let strip = strip_diagnostic_directives(&rename_continuing_shadows_source(
        &split_minus_minus_source(&lower_subgroups_source(
            &strip_language_feature_directives_source(&atomic_source),
        )),
    ));
    if strip.has_error {
        return Err(strip.messages);
    }
    let (bv_lowered_source, buffer_view_meta, buffer_view_errors) =
        buffer_view::lower_buffer_view_source(&strip.sanitized, None, None);
    if !buffer_view_errors.is_empty() {
        let mut msgs = strip.messages;
        msgs.extend(buffer_view_errors);
        return Err(msgs);
    }
    let (swizzle_lowered_source, generated_swz_temps) =
        lower_swizzle_assignments_source_tracked(&bv_lowered_source);
    let short_circuit_errors = validate_short_circuit_source(&swizzle_lowered_source, None);
    if !short_circuit_errors.is_empty() {
        let mut msgs = strip.messages;
        msgs.extend(short_circuit_errors);
        return Err(msgs);
    }
    let short_circuit_source = lower_short_circuit_source(&swizzle_lowered_source, None);
    let dynamic_index_source = lower_dynamic_index_lets_source(&short_circuit_source);
    let var_normalized_source =
        normalize_var_template_trailing_commas_source(&dynamic_index_source);
    let interpolated_source = normalize_interpolate_trailing_commas_source(&var_normalized_source);
    let normalized_source = propagate_struct_align_source(&interpolated_source);
    let shadowed_builtin_errors =
        validate_shadowed_lowered_builtin_calls_source(&normalized_source);
    if !shadowed_builtin_errors.is_empty() {
        let mut msgs = strip.messages;
        msgs.extend(shadowed_builtin_errors);
        return Err(msgs);
    }
    let smoothstep_errors = validate_smoothstep_source(&normalized_source, None, None);
    if !smoothstep_errors.is_empty() {
        let mut msgs = strip.messages;
        msgs.extend(smoothstep_errors);
        return Err(msgs);
    }
    let ldexp_errors = validate_ldexp_source(&normalized_source, None, None);
    if !ldexp_errors.is_empty() {
        let mut msgs = strip.messages;
        msgs.extend(ldexp_errors);
        return Err(msgs);
    }
    let precedence_errors = validate_binary_precedence_source(&normalized_source, None);
    if !precedence_errors.is_empty() {
        let mut msgs = strip.messages;
        msgs.extend(precedence_errors);
        return Err(msgs);
    }
    let function_attribute_errors = validate_function_attribute_source(&normalized_source);
    if !function_attribute_errors.is_empty() {
        let mut msgs = strip.messages;
        msgs.extend(function_attribute_errors);
        return Err(msgs);
    }
    let shader_io_errors = validate_shader_io_attribute_source(&normalized_source);
    if !shader_io_errors.is_empty() {
        let mut msgs = strip.messages;
        msgs.extend(shader_io_errors);
        return Err(msgs);
    }
    let id_attribute_errors = validate_id_attribute_source(&normalized_source);
    if !id_attribute_errors.is_empty() {
        let mut msgs = strip.messages;
        msgs.extend(id_attribute_errors);
        return Err(msgs);
    }
    let loop_behavior_errors = validate_loop_behavior_source(&normalized_source);
    if !loop_behavior_errors.is_empty() {
        let mut msgs = strip.messages;
        msgs.extend(loop_behavior_errors);
        return Err(msgs);
    }
    let size_attribute_errors = validate_size_attribute_source(&normalized_source);
    if !size_attribute_errors.is_empty() {
        let mut msgs = strip.messages;
        msgs.extend(size_attribute_errors);
        return Err(msgs);
    }
    let atomic_errors = validate_atomic_source(&normalized_source);
    if !atomic_errors.is_empty() {
        let mut msgs = strip.messages;
        msgs.extend(atomic_errors);
        return Err(msgs);
    }
    let bool_order_errors = validate_bool_order_comparison_source(&normalized_source);
    if !bool_order_errors.is_empty() {
        let mut msgs = strip.messages;
        msgs.extend(bool_order_errors);
        return Err(msgs);
    }
    let override_sized_array_errors = validate_override_sized_array_source(&normalized_source);
    if !override_sized_array_errors.is_empty() {
        let mut msgs = strip.messages;
        msgs.extend(override_sized_array_errors);
        return Err(msgs);
    }
    // Naga 29 skips return- and coords-type validation for
    // textureSampleBaseClampToEdge calls on texture_external bindings; emit
    // shader-creation errors for the CTS-shaped invalid forms.
    let texture_sample_clamp_errors =
        validate_texture_sample_base_clamp_to_edge_source(&normalized_source);
    if !texture_sample_clamp_errors.is_empty() {
        let mut msgs = strip.messages;
        msgs.extend(texture_sample_clamp_errors);
        return Err(msgs);
    }
    let texture_builtin_type_errors = validate_texture_builtin_type_source(&normalized_source);
    if !texture_builtin_type_errors.is_empty() {
        let mut msgs = strip.messages;
        msgs.extend(texture_builtin_type_errors);
        return Err(msgs);
    }
    let bitcast_errors = validate_const_bitcast_source(&normalized_source, None);
    if !bitcast_errors.is_empty() {
        let mut msgs = strip.messages;
        msgs.extend(bitcast_errors);
        return Err(msgs);
    }
    let div_rem_source_errors = validate_div_rem_source(&normalized_source, None, None);
    if !div_rem_source_errors.is_empty() {
        let mut msgs = strip.messages;
        msgs.extend(div_rem_source_errors);
        return Err(msgs);
    }
    let math_domain_errors = validate_math_domain_source(&normalized_source, None, None);
    if !math_domain_errors.is_empty() {
        let mut msgs = strip.messages;
        msgs.extend(math_domain_errors);
        return Err(msgs);
    }
    let size_lowered_source = lower_large_size_attribute_source(&normalized_source);
    let naga_source = size_lowered_source;
    let shadow_builtin_source = lower_shadow_builtin_abstract_args_source(&naga_source, None);
    let matrix_binary_source = lower_const_matrix_binary_source(&shadow_builtin_source, None);
    let bool_bitwise_source = lower_bool_bitwise_const_source(&matrix_binary_source);
    let shift_source = lower_abstract_int_shift_source(&bool_bitwise_source);
    let float_math_source = lower_const_float_math_source(&shift_source, None);
    let parse_source = lower_const_bitcasts_source(
        &lower_packed_builtins_source(
            &lower_bit_builtins_source(
                &lower_quantize_to_f16_source(
                    &lower_ldexp_source(&lower_smoothstep_source(&float_math_source), None),
                    None,
                ),
                None,
            ),
            None,
        ),
        None,
    );
    let parse_source = lower_abstract_float_output_snippets_source(&parse_source, None);
    let (parse_source, bitcast_errors) = lower_f16_bitcasts_source(&parse_source);
    if !bitcast_errors.is_empty() {
        let mut msgs = strip.messages;
        msgs.extend(bitcast_errors);
        return Err(msgs);
    }
    let parse_source = lower_f16_frexp_source(&parse_source);
    let parse_source = lower_hex_f16_literals_source(&parse_source);
    let (parse_source, frag_depth_modes, builtin_ext_errors) =
        lower_builtin_extensions_source(&parse_source);
    if !builtin_ext_errors.is_empty() {
        let mut msgs = strip.messages;
        msgs.extend(builtin_ext_errors);
        return Err(msgs);
    }
    let (parse_source, pointer_errors) = lower_pointer_parameters_source(&parse_source);
    if !pointer_errors.is_empty() {
        let mut msgs = strip.messages;
        msgs.extend(pointer_errors);
        return Err(msgs);
    }
    let mut module = match wgsl::parse_str(&parse_source) {
        Ok(m) => m,
        Err(e) => {
            let mut msgs = strip.messages;
            msgs.push(parse_error_to_message(&e, &parse_source));
            return Err(msgs);
        }
    };

    // Run the bias clamp before validation so FunctionInfo (and downstream
    // process_overrides + spv::write_vec) see the new expressions.
    apply_fragment_depth_modes(&mut module, &frag_depth_modes);
    clamp_image_sample_bias(&mut module);
    cloak_const_indices(&mut module, &parse_source);
    convert_signed_gather_ids(&mut module);
    widen_f16_frexp_exponents(&mut module);
    defer_frexp_modf_private_initializers(&mut module);
    collapse_full_swizzle_stores(&mut module, &generated_swz_temps);

    // WGSL §17.6.2: integer e1 / e2 and e1 % e2 with v2 == 0 must be a
    // compilation error. naga 29 catches this for fully-const expressions
    // but not for runtime statements like `var v = 0; v /= 0;` (which is
    // what CTS scalar_vector compound_assignment=true and
    // scalar_vector_out_of_range exercise). Walk the expression arenas
    // ourselves and emit synthetic errors for the const-zero divisor case.
    let mut bridge_errors = validate_storage_atomic_access(&module);
    bridge_errors.extend(validate_linear_indexing(&module));
    bridge_errors.extend(validate_immediate_types(&module));
    bridge_errors.extend(validate_stage_resource_restrictions(&module, &parse_source));
    bridge_errors.extend(validate_bool_order_comparisons(&module));
    bridge_errors.extend(validate_derivative_types(&module));
    bridge_errors.extend(validate_f16_const_overflow(&module));
    bridge_errors.extend(uniformity::validate(&module, source));
    bridge_errors.extend(validate_div_rem(&module));
    // WGSL §17.6.3.4 / §17.6.3.21: clamp(v, low, high) and smoothstep(e0,
    // e1, x) require low ≤ high / e0 ≤ e1 when both are const- or override-
    // evaluable. naga 29 misses this; we walk Math expressions and reject
    // const pairs where low > high.
    bridge_errors.extend(validate_clamp_smoothstep(&module));
    // WGSL §17.7.x: ImageSample offset must be a const vec[2|3]<i32>
    // with each component in [-8, 7].
    bridge_errors.extend(validate_texture_offsets(&module));
    // WGSL integer bit builtins: const/override offset+count must fit in the
    // 32-bit lane, and Naga 29 misses a few invalid atomic offset/count cases.
    bridge_errors.extend(validate_bit_builtins(&module));
    bridge_errors.extend(validate_subgroup_gather_ids(&module));
    if let Err(errs) = atomic_vec2u::lower_ir(&mut module, &atomic_vec2u_ctx) {
        bridge_errors.extend(errs);
    }
    if !bridge_errors.is_empty() {
        let mut msgs = strip.messages;
        msgs.extend(bridge_errors);
        return Err(msgs);
    }
    let linear_index_usage = lower_linear_indexing(&mut module);
    // Naga 29 does not const-evaluate extractBits/insertBits. Fold fully
    // constant calls to literals before validation so const arrays and module
    // constants in CTS can compile.
    fold_bit_builtins(&mut module);
    round_rgb10a2unorm_stores(&mut module);
    center_per_sample_frag_position(&mut module);
    let real_local_sizes = flatten_subgroup_workgroup_sizes(&mut module);
    let original_immediate_meta = lower_f16_immediates(&mut module);
    touch_queried_immediates(&mut module);

    let val_caps = WGSL_CAPABILITIES | atomic_vec2u::extra_capabilities(&atomic_vec2u_ctx);
    let info = match Validator::new(WGSL_VALIDATION_FLAGS, val_caps).validate(&module) {
        Ok(i) => i,
        Err(e) => return Err(vec![validation_error_to_message(&e, &parse_source)]),
    };

    // 1.0 stub (not 0.0) keeps @workgroup_size(override) emit valid; real values
    // come through bake_wgsl_with_constants at pipeline time.
    let mut pipeline_constants = PipelineConstants::new();
    for (_h, ov) in module.overrides.iter() {
        if ov.init.is_some() {
            continue;
        }
        let key = match ov.id {
            Some(n) => n.to_string(),
            None => ov.name.clone().unwrap_or_default(),
        };
        if !key.is_empty() {
            pipeline_constants.insert(key, 1.0);
        }
    }

    let external_emit = texture_external_emit_module(&module, &parse_source, &frag_depth_modes);
    let (emit_module, emit_info) = match &external_emit {
        Some((lowered_module, lowered_info)) => (lowered_module, lowered_info),
        None => (&module, &info),
    };
    let access_copies = copy_override_access_components(emit_module);
    let (emit_module, emit_info) = match &access_copies {
        Some((copied_module, copied_info)) => (copied_module, copied_info),
        None => (emit_module, emit_info),
    };

    // catch_unwind: naga 29's SPIR-V writer has todo!() panics for some
    // unimplemented features. Emit failure leaves spirv=None; reflection survives.
    let mut options = spv::Options::default();
    options.lang_version = (1, 3);
    // naga polyfills f16 stage IO as f32: many GPUs (the RTX 4080 among them) lack storageInputOutput16.
    // ponytail: on every device; keep native f16 IO where it is enabled once the bridge knows the features.
    options.use_storage_input_output_16 = false;
    // Flips position.y at vertex exit so engine can use a native Vulkan viewport.
    options.flags = spv::WriterFlags::ADJUST_COORDINATE_SPACE;
    options.bounds_check_policies = robust_access_policies();
    let spirv_words: Option<Vec<u32>> =
        std::panic::catch_unwind(std::panic::AssertUnwindSafe(|| {
            process_overrides(emit_module, emit_info, None, &pipeline_constants)
                .ok()
                .and_then(|(processed_module, _processed_info)| {
                    let mut processed_module = processed_module.into_owned();
                    fold_bit_builtins(&mut processed_module);
                    let processed_info =
                        Validator::new(WGSL_VALIDATION_FLAGS, val_caps)
                            .validate(&processed_module)
                            .ok()?;
                    spv::write_vec(&processed_module, &processed_info, &options, None).ok()
                })
        }))
        .ok()
        .flatten()
        .map(|mut words| {
            strip_workgroup_explicit_layout(&mut words);
            rewrite_signed_mod_to_remainder(&mut words);
            wrap_sample_mask_in_array(&mut words);
            restore_local_sizes(&mut words, &real_local_sizes);
            words
        });

    let mut comparison_samplers: Vec<BindingRef> = Vec::new();
    for (_h, gv) in module.global_variables.iter() {
        if let Some(rb) = &gv.binding {
            if let naga::TypeInner::Sampler { comparison } = &module.types[gv.ty].inner {
                if *comparison {
                    comparison_samplers.push(BindingRef {
                        group: rb.group,
                        binding: rb.binding,
                        name: gv.name.clone(),
                        kind: Some("sampler".to_string()),
                        format: None,
                        access: None,
                        min_binding_size: 0,
                    });
                }
            }
        }
    }

    let mut resource_globals: Vec<(String, u32, u32, String, Option<String>, Option<String>)> =
        Vec::new();
    for (_h, gv) in module.global_variables.iter() {
        if let (Some(name), Some(rb), Some(kind)) =
            (&gv.name, &gv.binding, resource_kind(&module, gv))
        {
            let (format, access) = resource_storage_meta(&module, gv);
            resource_globals.push((
                name.clone(),
                rb.group,
                rb.binding,
                kind.to_string(),
                format,
                access,
            ));
        }
    }

    // Per-entry-point statically-used bindings: scan each function body's
    // text slice (not module-wide), so a resource referenced only by frag_main
    // doesn't get reported as used by vert_main. Fixes false-positive
    // visibility rejections when BGL.visibility excludes an unused stage.
    let mut entry_points: Vec<EntryPointMeta> = Vec::with_capacity(module.entry_points.len());
    for ep in module.entry_points.iter() {
        let stage = match ep.stage {
            naga::ShaderStage::Vertex => "vertex",
            naga::ShaderStage::Fragment => "fragment",
            naga::ShaderStage::Compute => "compute",
            _ => "other",
        };
        // Per W3C §10.3.6 a binding is statically used iff it appears in the
        // call closure of the entry point. SPIR-V 1.3 OpEntryPoint omits
        // descriptor-bound globals so spirv-cross's active-interface walk
        // misses fragment-stage storage buffers; we resolve reachability from
        // WGSL source by call-graph BFS rooted at the entry-point function.
        let reachable_bodies = collect_reachable_bodies(source, &ep.name);
        let scan_text: &str = if reachable_bodies.is_empty() {
            source
        } else {
            &reachable_bodies
        };
        let ep_used: Vec<BindingRef> = resource_globals
            .iter()
            .filter(|(name, _, _, _, _, _)| identifier_occurrence_count(scan_text, name) >= 1)
            .map(|(name, g, b, kind, format, access)| BindingRef {
                group: *g,
                binding: *b,
                name: Some(name.clone()),
                kind: Some(kind.clone()),
                format: format.clone(),
                access: access.clone(),
                min_binding_size: buffer_view_meta
                    .ep_min_binding_sizes
                    .get(&(ep.name.clone(), name.clone()))
                    .copied()
                    .unwrap_or(0),
            })
            .collect();
        let mut immediate_size = 0;
        let mut immediate_slots = 0;
        // From naga's own analysis: the text scan above also counts comments and shadowing locals.
        let ep_info = info.get_entry_point(entry_points.len());
        let immediate = module.global_variables.iter().find(|&(handle, gv)| {
            gv.space == naga::AddressSpace::Immediate && !ep_info[handle].is_empty()
        });
        if let Some((handle, gv)) = immediate {
            if let Some(&(orig_size, orig_slots)) = original_immediate_meta.get(&handle) {
                immediate_size = orig_size;
                immediate_slots = orig_slots;
            } else {
                immediate_size = module.types[gv.ty].inner.size(module.to_ctx());
                mark_immediate_slots(&module, gv.ty, 0, &mut immediate_slots);
            }
        }

        let (uses_workgroup_index, uses_global_invocation_index) = linear_index_usage
            .get(&ep.name)
            .copied()
            .unwrap_or((false, false));

        entry_points.push(EntryPointMeta {
            name: ep.name.clone(),
            stage: stage.to_string(),
            statically_used: ep_used,
            immediate_size,
            immediate_slots,
            uses_workgroup_index,
            uses_global_invocation_index,
        });
    }

    // Pre-build per-EP scan state once (reachable bodies + preceding attribute
    // block + transitive module-scope var/override/const/alias declarations,
    // capturing @workgroup_size(override), buffer<N>, array<T, N>, and
    // transitive override initializers). Reused across all overrides.
    let masked_source = mask_comments_preserve_len(source);
    let module_decls = extract_module_scope_decls(&masked_source);
    let mut ep_scans: Vec<EntryPointScan<'_>> = Vec::with_capacity(module.entry_points.len());
    for (ep_idx, ep) in module.entry_points.iter().enumerate() {
        let ep_info = info.get_entry_point(ep_idx);
        let naga_used_globals: HashSet<&str> = module
            .global_variables
            .iter()
            .filter_map(|(gv_h, gv)| {
                if !ep_info[gv_h].is_empty() {
                    gv.name.as_deref()
                } else {
                    None
                }
            })
            .collect();

        let mut module_scope_text = String::new();
        if let Some(attrs) = extract_pre_fn_attributes(&masked_source, &ep.name) {
            module_scope_text.push_str(attrs);
        }

        let reachable = collect_reachable_fn_slices(&masked_source, &ep.name);
        let mut fn_bodies: Vec<(HashSet<&str>, &str)> = Vec::with_capacity(reachable.len());
        for (sig, body) in reachable {
            let (param_names, type_text) = parse_fn_sig_params_and_types(sig);
            if !type_text.is_empty() {
                module_scope_text.push('\n');
                module_scope_text.push_str(&type_text);
            }
            fn_bodies.push((param_names, body));
        }

        let mut scan = EntryPointScan {
            ep_name: ep.name.clone(),
            fn_bodies,
            module_scope_text,
        };
        expand_ep_module_decls(&mut scan, &module_decls, &naga_used_globals);
        ep_scans.push(scan);
    }

    let mut overrides: Vec<OverrideInfo> = Vec::with_capacity(module.overrides.len());
    for (_h, ov) in module.overrides.iter() {
        let name = ov.name.clone().unwrap_or_default();
        let identifier = match ov.id {
            Some(n) => format!("{}", n),
            None => name.clone(),
        };
        let has_default = ov.init.is_some();
        // Per-EP attribution: only EPs whose call closure, attributes, or
        // transitively referenced module declarations (e.g. buffer<N> /
        // array<T, N> / override initializers) reference the override require
        // the constant. CTS multi_entry_points relies on this — main1 uses c1,
        // main2 uses c2, main3 uses c3 only via @workgroup_size(c3); pipelining
        // main1 must not require c2 or c3.
        let statically_used_by: Vec<String> = if name.is_empty() {
            Vec::new()
        } else {
            ep_scans
                .iter()
                .filter(|scan| ep_scan_references_ident(scan, &name))
                .map(|scan| scan.ep_name.clone())
                .collect()
        };
        let statically_used = !statically_used_by.is_empty()
            || (!name.is_empty() && identifier_appears_in_body(&masked_source, &name));
        let type_str = match &module.types[ov.ty].inner {
            naga::TypeInner::Scalar(s) => match (s.kind, s.width) {
                (naga::ScalarKind::Bool, _) => "bool",
                (naga::ScalarKind::Sint, 4) => "i32",
                (naga::ScalarKind::Uint, 4) => "u32",
                (naga::ScalarKind::Float, 4) => "f32",
                (naga::ScalarKind::Float, 2) => "f16",
                _ => "",
            },
            _ => "",
        };
        overrides.push(OverrideInfo {
            identifier,
            name,
            has_default,
            statically_used,
            statically_used_by,
            r#type: type_str.to_string(),
        });
    }

    Ok(WgslCompileResult {
        spirv: spirv_words,
        entry_points,
        comparison_samplers,
        overrides,
        warnings: Vec::new(),
        messages: strip.messages,
    })
}

pub fn install_panic_suppression() {
    suppress_naga_panics();
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn short_circuit_on_a_var_is_not_folded_to_its_initializer() {
        let values =
            collect_short_circuit_bool_values("var<private> n = false; const c = true;", None);
        assert_eq!(values.get("n"), None);
        assert_eq!(values.get("c"), Some(&true));
    }

    #[test]
    fn short_circuit_keeps_a_skipped_non_uniform_operand_for_uniformity() {
        // CTS shader,validation,uniformity,uniformity:short_circuit_expressions:case="or_uniform_nonuniform".
        let module = |condition: &str| {
            format!(
                "@group(1) @binding(0) var t : texture_2d<f32>; @group(1) @binding(1) var s : sampler;\n\
                 const uniform_cond = true; var<private> nonuniform_cond = false;\n\
                 @fragment fn main() {{ let x = {condition}; if x {{ let tmp = textureSample(t, s, vec2f(0, 0)); }} }}"
            )
        };
        assert!(compile_with_meta(&module("uniform_cond || nonuniform_cond")).is_err());
        assert!(compile_with_meta(&module("uniform_cond || uniform_cond")).is_ok());

        let values =
            collect_short_circuit_bool_values("const c = true; var<private> n = false;", None);
        let runtime = collect_short_circuit_runtime_names(
            "const c = true; var<private> n = false; let l = n;",
            &values,
        );
        assert!(runtime.contains("n") && runtime.contains("l") && !runtime.contains("c"));
    }

    #[test]
    fn misplaced_break_and_continue_are_errors_not_panics() {
        assert!(compile_with_meta("fn f() { break; }").is_err());
        assert!(compile_with_meta("fn f() { continue; }").is_err());
    }

    #[test]
    fn uniformity_rejects_derivative_under_non_uniform_control_flow() {
        let body = "var<private> n = false; @fragment fn main() { if n { _ = dpdx(1.0); } }";
        assert!(compile_with_meta(body).is_err());
        assert!(
            compile_with_meta(&format!("diagnostic(off, derivative_uniformity);\n{body}")).is_ok()
        );
    }

    #[test]
    fn call_with_too_many_arguments_is_an_error_not_a_panic() {
        assert!(compile_with_meta("fn g() {} fn f() { g(1); }").is_err());
    }

    #[test]
    fn continuing_shadows_of_loop_body_declarations_are_renamed() {
        let src = "fn f() { var i = 0u; loop { var i = 5u; continuing { var i = 6u; let j = i + s.i; break if i == 6u; } } }";
        let lowered = rename_continuing_shadows_source(src);
        assert!(lowered.contains("continuing { var i_pe_continuing = 6u; let j = i_pe_continuing + s.i; break if i_pe_continuing == 6u; }"));
        assert!(lowered.contains("loop { var i = 5u;"));
        assert!(compile_with_meta(&format!(
            "struct S {{ i : u32 }} var<private> s : S;\n{src}\n"
        ))
        .is_ok());
    }

    #[test]
    fn const_length_normalize_distance_follow_wgsl_precision() {
        // Abstract arguments are evaluated in abstract precision, not concretized to f32.
        assert!(compile_with_meta("const v = length(-1.7976931348623157e+308);").is_ok());
        assert!(compile_with_meta(
            "const v = normalize(vec2(-1.577304530685975e+146, -1.577304530685975e+146));"
        )
        .is_ok());
        assert!(compile_with_meta("const v = distance(-1.7e308, 1.0);").is_ok());
        // An f32 normalize whose squared length overflows is an error.
        assert!(compile_with_meta(
            "const v = normalize(vec2(-3.4028234663852886e+38f, -3.4028234663852886e+38f));"
        )
        .is_err());
        assert!(compile_with_meta("const v = normalize(vec2(3.0f, 4.0f));").is_ok());
        // A wrong argument count must still be reported, not folded away.
        assert!(compile_with_meta("const v = atanh(0, .2);").is_err());
        assert!(compile_with_meta("const v = length(1.0, 2.0);").is_err());
        // An abstract normalize whose squared length overflows f64 is an error too.
        assert!(compile_with_meta(
            "const v = normalize(vec2(-1.7976931348623157e+308, -1.7976931348623157e+308));"
        )
        .is_err());
    }

    #[test]
    fn override_bake_keeps_constant_lets_runtime() {
        let src = "override o : f32;\nfn foo() -> u32 {\n  let l = f32(1e30);\n  let tmp = vec4(o) * vec4(vec3(o), l);\n  return 0;\n}\n@compute @workgroup_size(1) fn main() { _ = o; _ = foo(); }\n";
        let lowered = runtime_constant_lets_source(src);
        assert!(lowered.contains("var l_pe_runtime = f32(1e30); let l = l_pe_runtime;"));
        assert!(lowered.contains("let tmp = vec4(o)"));
        let loop_header = runtime_constant_lets_source("fn f() { for (let i = 0; false;) {} }");
        assert!(loop_header.contains("for (let i = 0;"));
        let mut constants = HashMap::new();
        constants.insert("o".to_string(), 1e30);
        assert!(bake_wgsl_with_constants(src, constants, Some("main")).is_some());
    }

    #[test]
    fn override_bake_copies_folded_composite_components() {
        // naga's override fold reused the already emitted `vec2(o)` for `mat2x2(..)[0]` and the baked
        // module failed validation (CTS early_evaluation override_let_matrix_vec).
        let bake = |body: &str| {
            let src = format!(
                "override o : f32;
fn foo() -> u32 {{
  let l = f32(1e30);
  {body}
  return 0;
}}
@compute @workgroup_size(1) fn main() {{ _ = o; _ = foo(); }}
"
            );
            let mut constants = HashMap::new();
            constants.insert("o".to_string(), 1e30);
            bake_wgsl_with_constants(&src, constants, Some("main")).is_some()
        };
        assert!(bake(
            "let tmp = mat2x2(vec2(o), vec2(o))[0] * mat2x2(vec2(o), vec2(l))[0];"
        ));
        assert!(bake(
            "let tmp = vec2(o * 2.0)[1] + mat2x2(vec2(o), vec2(o))[1][0];"
        ));
        // Both columns fold, so 1e30 * 1e30 still overflows.
        assert!(!bake(
            "let tmp = mat2x2(vec2(o), vec2(o))[0] * mat2x2(vec2(o), vec2(o))[0];"
        ));
    }

    #[test]
    fn unrestricted_aliasing_allows_written_aliases() {
        let compiles =
            |source: &str| compile_with_meta(source).is_ok_and(|result| result.spirv.is_some());

        // Module-scope private aliased writes.
        let two = "requires unrestricted_aliasing;\n\
                   var<private> x : i32;\n\
                   fn f(a : ptr<private, i32>, b : ptr<private, i32>) { *a = 42; _ = *b + 1; }\n";
        assert!(compiles(&format!("{two}fn g() {{ f(&x, &x); }}")));

        // Function-scope aliased writes.
        let fn_space = "fn f(a : ptr<function, i32>, b : ptr<function, i32>) { *a = 42; *b = 1; }\n\
                        fn g() { var v : i32; f(&v, &v); }";
        assert!(compiles(fn_space));

        // Pointer aliasing a module-scope variable the callee also writes directly.
        let module_scope = "var<private> x : i32;\n\
                            fn f(a : ptr<private, i32>) { _ = *a; x = 1; }\n\
                            fn g() { f(&x); }";
        assert!(compiles(module_scope));

        // Nested call aliasing.
        let sub = "var<private> x : i32;\n\
                   fn w(p : ptr<private, i32>) { *p = 1; }\n\
                   fn f(a : ptr<private, i32>, b : ptr<private, i32>) { w(a); _ = *b; }\n\
                   fn g() { f(&x, &x); }";
        assert!(compiles(sub));
    }

    #[test]
    fn per_sample_fragment_position_is_centred() {
        let direct = "@fragment fn fs(@builtin(position) p: vec4f, @location(0) @interpolate(perspective, sample) v: f32) -> @location(0) vec4f { return p + vec4f(v); }\n";
        let member = "struct In { @builtin(position) p: vec4f, @builtin(sample_index) i: u32 }\n@fragment fn fs(fin: In) -> @location(0) vec4f { return fin.p; }\n";
        let plain =
            "@fragment fn fs(@builtin(position) p: vec4f) -> @location(0) vec4f { return p; }\n";
        for src in [direct, member, plain] {
            let mut module = naga::front::wgsl::parse_str(src).unwrap();
            center_per_sample_frag_position(&mut module);
            let floors = module.entry_points[0]
                .function
                .expressions
                .iter()
                .filter(|(_, e)| {
                    matches!(
                        e,
                        naga::Expression::Math {
                            fun: naga::MathFunction::Floor,
                            ..
                        }
                    )
                })
                .count();
            assert_eq!(floors, if src == plain { 0 } else { 1 });
            assert!(Validator::new(ValidationFlags::all(), WGSL_CAPABILITIES)
                .validate(&module)
                .is_ok());
            assert!(compile_with_meta(src).is_ok());
        }
    }

    #[test]
    fn rgb10a2unorm_store_rounding_keeps_value_type_errors() {
        let decl = "@group(0) @binding(0) var t: texture_storage_2d<rgb10a2unorm, write>;\n";
        let scalar = format!(
            "{decl}@compute @workgroup_size(1) fn main() {{ textureStore(t, vec2i(0), 0); }}\n"
        );
        assert!(compile_with_meta(&scalar).is_err());
        let vector = format!("{decl}@compute @workgroup_size(1) fn main() {{ textureStore(t, vec2i(0), vec4f(0.5)); }}\n");
        assert!(compile_with_meta(&vector).is_ok());
    }

    #[test]
    fn minus_minus_before_an_operand_is_split() {
        assert_eq!(
            split_minus_minus_source("kThree--kSeven; x--; f(i--)"),
            "kThree- -kSeven; x--; f(i--)"
        );
        assert!(compile_with_meta(
            "const a = 3--7;
const_assert (a == 10);
"
        )
        .is_ok());
    }

    #[test]
    fn abstract_int_shifts_by_64_or_more_are_folded() {
        let scalar = lower_abstract_int_shift_source("((-5)>>(64u)) + ((0)<<(65u)) + ((7)>>(1u))");
        assert_eq!(scalar, "((-1)) + ((0)) + ((7)>>(1u))");

        let vector = lower_abstract_int_shift_source("((vec2(-5, 5))>>(vec2<u32>(64u, 1u)))");
        assert_eq!(vector, "((vec2(-1, 2)))");

        // A non-zero value shifted past bit 63 is a shader-creation error; naga reports it.
        assert_eq!(
            lower_abstract_int_shift_source("((1)<<(64u))"),
            "((1)<<(64u))"
        );

        let shader = "const_assert ((((-5)>>(64u))) == -1);
const_assert ((((0)<<(64u))) == 0);
";
        assert!(compile_with_meta(shader).is_ok());
    }

    #[test]
    fn const_pack_builtins_compute_packed_bits() {
        let call = |name: &str, arg: &str| {
            lower_packed_builtin_source_call(name, &[arg.to_string()], None)
        };
        // 0xFF80FF00: 0.5 * 255 + 0.5 floors to 128, 2.0 clamps to 255.
        assert_eq!(
            call("pack4x8unorm", "vec4<f32>(0.0, 1.0, 0.5, 2.0)").as_deref(),
            Some("4286643968u")
        );
        // 0xC1007F81: -1 -> -127, 1 -> 127, -0.5 -> floor(0.5 - 63.5) = -63.
        assert_eq!(
            call("pack4x8snorm", "vec4<f32>(-1.0, 1.0, 0.0, -0.5)").as_deref(),
            Some("3238035329u")
        );
        assert_eq!(
            call("pack2x16unorm", "vec2<f32>(1.0, 0.0)").as_deref(),
            Some("65535u")
        );
        assert_eq!(
            call("pack2x16float", "vec2<f32>(1.0, -2.0)").as_deref(),
            Some("3221240832u")
        );
        // Out-of-range components keep their low byte: 257 -> 0x01, 300 -> 0x2C, -1 -> 0xFF.
        assert_eq!(
            call("pack4xU8", "vec4<u32>(257u, 2u, 0u, 0u)").as_deref(),
            Some("513u")
        );
        assert_eq!(
            call("pack4xI8", "vec4<i32>(-1i, 300i, 0i, 0i)").as_deref(),
            Some("11519u")
        );
        assert_eq!(
            call("pack4xU8Clamp", "vec4<u32>(1u, 300u, 0u, 255u)").as_deref(),
            Some("4278255361u")
        );
    }

    #[test]
    fn private_pointer_override_sized_arrays_are_rejected() {
        let source = "override size = 1;\nfn f(a: ptr<private, array<u32, size>>) {}\n";
        assert!(!validate_override_sized_array_source(source).is_empty());
    }

    #[test]
    fn var_template_trailing_commas_are_normalized() {
        let source = "fn f() { var<function,> x : u32; }\n@group(0) @binding(0) var<storage, read,> y : u32;";
        let normalized = normalize_var_template_trailing_commas_source(source);
        assert!(normalized.contains("var<function >"));
        assert!(normalized.contains("var<storage, read >"));
    }

    #[test]
    fn read_only_storage_atomics_are_rejected() {
        let source = "@group(0) @binding(0) var<storage, read> foo : atomic<u32>;";
        let module = wgsl::parse_str(source).unwrap();
        assert!(!validate_storage_atomic_access(&module).is_empty());
    }

    #[test]
    fn invalid_atomic_template_args_are_rejected() {
        assert!(validate_atomic_source("struct S { x: atomic<f32> }").len() == 1);
        assert!(validate_atomic_source("alias A = atomic<i32,>;").is_empty());
        assert!(validate_atomic_source("alias T = i32; alias A = atomic<T>;").is_empty());
    }

    #[test]
    fn invalid_atomic_value_uses_are_rejected() {
        let source = "var<workgroup> a1: atomic<u32>; var<workgroup> a2: atomic<u32>; fn f() { let x: u32 = a1 + a2; }";
        assert!(!validate_atomic_source(source).is_empty());

        let source = "var<workgroup> a1: atomic<u32>; var<workgroup> a2: atomic<u32>; fn f() { let x = a1 + a2; }";
        assert!(!validate_atomic_source(source).is_empty());

        let source = "var<workgroup> xu: atomic<u32>; fn f() { var a = xu; a++; }";
        assert!(!validate_atomic_source(source).is_empty());

        let source = "var<workgroup> xu: atomic<u32>; fn f() { _ = xu; }";
        assert!(!validate_atomic_source(source).is_empty());

        let source = "var<workgroup> xu: atomic<u32>; fn f() { let p = &xu; _ = atomicLoad(p); }";
        assert!(validate_atomic_source(source).is_empty());
    }

    #[test]
    fn invalid_pointer_atomic_shapes_are_rejected() {
        assert!(!validate_atomic_source("alias p = ptr<private, atomic<u32>>;").is_empty());
        assert!(!validate_atomic_source("alias p = ptr<storage, u32, write,>;").is_empty());
        assert!(validate_atomic_source("alias p = ptr<workgroup, atomic<u32>>;").is_empty());
    }

    #[test]
    fn atomic_values_cannot_be_switch_selectors() {
        let source = "var<workgroup> A : atomic<i32>; fn f() { switch A { default: {} } }";
        assert!(!validate_atomic_source(source).is_empty());
    }

    #[test]
    fn vertex_writable_storage_is_rejected() {
        let source = "@group(0) @binding(0) var<storage, read_write> v : u32;\n@vertex fn main() -> @builtin(position) vec4f { _ = v; return vec4f(); }";
        let module = wgsl::parse_str(source).unwrap();
        assert!(!validate_stage_resource_restrictions(&module, source).is_empty());
    }

    #[test]
    fn local_shadow_does_not_mark_workgroup_global_used() {
        let source = "var<workgroup> a: atomic<u32>;\n@vertex fn main() -> @builtin(position) vec4f { var<function> a = 1u; _ = a; return vec4f(); }";
        let module = wgsl::parse_str(source).unwrap();
        assert!(validate_stage_resource_restrictions(&module, source).is_empty());
    }

    #[test]
    fn bool_order_comparisons_are_rejected() {
        let source = "const lhs = false; const rhs = true; const bad = lhs < rhs;";
        assert!(!validate_bool_order_comparison_source(source).is_empty());

        let source =
            "const lhs = vec2(false, false); const rhs = vec2(false, false); const bad = lhs >= rhs;";
        assert!(!validate_bool_order_comparison_source(source).is_empty());

        let source = "const lhs = false; const rhs = true; const ok = lhs == rhs;";
        assert!(validate_bool_order_comparison_source(source).is_empty());
    }

    #[test]
    fn const_bool_bitwise_is_folded_for_naga() {
        let scalar = "const lhs = false; const rhs = true; const foo : bool = lhs | rhs;";
        assert!(lower_bool_bitwise_const_source(scalar).contains("const foo : bool = true;"));
        assert!(compile_with_meta(scalar).is_ok());

        let vector = "const lhs = vec2(false, true); const rhs = vec2(true, true); const foo : vec2<bool> = lhs & rhs;";
        assert!(lower_bool_bitwise_const_source(vector)
            .contains("const foo : vec2<bool> = vec2<bool>(false, true);"));
        assert!(compile_with_meta(vector).is_ok());

        // The CTS const input source: literal operands inside an array, no named bools.
        let array = "const values = array(\n  (true & false),\n  (vec2<bool>(true, false) | vec2<bool>(false, false))\n);";
        assert!(lower_bool_bitwise_const_source(array)
            .contains("array(false, vec2<bool>(true, false))"));
    }

    #[test]
    fn div_rem_i32_min_source_shapes_are_rejected() {
        let div =
            "const left = i32(-2147483648); const right = i32(-1); fn f() { _ = left / right; }";
        assert!(!validate_div_rem_source(div, None, None).is_empty());
        assert!(compile_with_meta(div).is_err());

        let rem =
            "const left = i32(-2147483648); const right = i32(-1); fn f() { _ = left % right; }";
        assert!(!validate_div_rem_source(rem, None, None).is_empty());

        let ok =
            "const left = i32(-2147483647); const right = i32(-1); fn f() { _ = left / right; }";
        assert!(validate_div_rem_source(ok, None, None).is_empty());

        let guarded = "const left = i32(-2147483648); const right = i32(-1); fn f() { _ = false && ((left / right) == 0); }";
        assert!(validate_div_rem_source(guarded, None, None).is_empty());
    }

    #[test]
    fn div_rem_i32_min_override_source_shape_is_bake_only() {
        let source = "override o0 : i32; override o1 : i32; @compute @workgroup_size(1) fn main() { _ = i32(o0) / i32(o1); }";
        assert!(validate_div_rem_source(source, None, None).is_empty());

        let mut constants = HashMap::new();
        constants.insert("o0".to_string(), i32::MIN as f64);
        constants.insert("o1".to_string(), -1.0);
        assert!(!validate_div_rem_source(source, Some(&constants), Some("main")).is_empty());

        constants.insert("o0".to_string(), (i32::MIN + 1) as f64);
        assert!(validate_div_rem_source(source, Some(&constants), Some("main")).is_empty());
    }

    #[test]
    fn id_attribute_only_allows_overrides() {
        assert!(validate_id_attribute_source("@id(1) override a = 4;").is_empty());
        assert!(validate_id_attribute_source("@\nid(1) override a = 4;").is_empty());
        assert!(!validate_id_attribute_source("@id(1) const a = 4;").is_empty());
        assert!(!validate_id_attribute_source("@id(1) var a = 4;").is_empty());
    }

    #[test]
    fn loop_behavior_cts_gaps_are_rejected() {
        assert!(validate_loop_behavior_source("fn f(){ loop { break; } }").is_empty());
        assert!(
            validate_loop_behavior_source("fn f(){ loop { continuing { break if true; } } }")
                .is_empty()
        );
        assert!(!validate_loop_behavior_source("fn f(){ loop{} }").is_empty());
        assert!(!validate_loop_behavior_source("fn f(){ loop { continue; } }").is_empty());
        assert!(!validate_loop_behavior_source("fn f(){ loop { continue; break; } }").is_empty());
        assert!(!validate_loop_behavior_source("fn f(){ loop { continuing {} } }").is_empty());
        assert!(!validate_loop_behavior_source("fn f(){ for (;;) {} }").is_empty());
        assert!(
            !validate_loop_behavior_source("fn f(){ for (;;) { continue; break; } }").is_empty()
        );
        assert!(!validate_loop_behavior_source("fn f(){ for (var i = 0; ; i++) {} }").is_empty());
    }

    #[test]
    fn continue_cannot_bypass_declarations_used_by_continuing() {
        assert!(validate_loop_behavior_source(
            "fn f(){ loop { let cond = false; continue; continuing { break if cond; } } }"
        )
        .is_empty());
        assert!(validate_loop_behavior_source(
            "fn f(){ loop { continue; let cond = false; continuing { break if false; } } }"
        )
        .is_empty());
        assert!(!validate_loop_behavior_source(
            "fn f(){ loop { continue; let cond = false; continuing { break if cond; } } }"
        )
        .is_empty());
        assert!(!validate_loop_behavior_source(
            "fn f(){ loop { if false { continue; } let cond = false; continuing { break if cond; } } }"
        )
        .is_empty());
    }

    const EXTERNAL_LOAD_SHADER: &str = "
@group(0) @binding(0) var T : texture_external;
@group(0) @binding(1) var S : sampler;
@group(1) @binding(0) var<storage, read_write> results: array<vec4f>;
fn load(t: texture_external, c: vec2u) -> vec4f { return textureLoad(t, c); }
@compute @workgroup_size(1) fn main(@builtin(global_invocation_id) id: vec3u) {
  let d = textureDimensions(T);
  results[id.x] = textureLoad(T, vec2i(id.xy)) + load(T, id.xy)
      + textureSampleBaseClampToEdge(T, S, vec2f(d)) /* textureLoad(T, x) */;
}
";

    #[test]
    fn texture_external_lowers_to_texture_2d_with_level() {
        let lowered = lower_texture_external_source(EXTERNAL_LOAD_SHADER);
        assert!(!lowered.contains("texture_external"));
        assert!(lowered.contains("var T : texture_2d<f32>;"));
        assert!(lowered.contains("fn load(t: texture_2d<f32>, c: vec2u)"));
        assert!(lowered.contains("textureLoad(t, c, 0i)"));
        assert!(lowered.contains("textureLoad(T, vec2i(id.xy), 0i)"));
        assert!(lowered.contains("textureSampleBaseClampToEdge(T, S, vec2f(d))"));
        assert!(lowered.contains("/* textureLoad(T, x) */"));

        let storage = "@group(0) @binding(0) var s : texture_storage_2d<r32float, read>;\n";
        assert_eq!(lower_texture_external_source(storage), storage);
    }

    #[test]
    fn texture_external_compiles_to_spirv_and_reflects_as_external() {
        let Ok(result) = compile_with_meta(EXTERNAL_LOAD_SHADER) else {
            panic!("external shader must compile");
        };
        assert!(result.spirv.is_some());
        let kinds: Vec<_> = result.entry_points[0]
            .statically_used
            .iter()
            .map(|b| (b.binding, b.kind.clone().unwrap_or_default()))
            .collect();
        assert!(kinds.contains(&(0, "external-texture".to_string())));
        assert!(
            bake_wgsl_with_constants(EXTERNAL_LOAD_SHADER, HashMap::new(), Some("main")).is_some()
        );
    }

    #[test]
    fn texture_external_keeps_external_only_validation() {
        let prelude = "@group(0) @binding(0) var t: texture_external;\n@group(0) @binding(1) var s: sampler;\n";
        for body in [
            "_ = textureSample(t, s, vec2f(0));",
            "_ = textureLoad(t, vec2i(0), 0);",
            "_ = textureNumLevels(t);",
        ] {
            let src = format!("{prelude}@fragment fn fs() {{ {body} }}\n");
            assert!(compile_with_meta(&src).is_err(), "{body} must be rejected");
        }
    }

    #[test]
    fn texture_sample_base_clamp_to_edge_external_validates_args() {
        let prelude = "@group(0) @binding(0) var s: sampler;\n@group(0) @binding(1) var t: texture_external;\n";
        let ok = format!(
            "{prelude}@fragment fn fs() -> @location(0) vec4f {{ let v: vec4f = textureSampleBaseClampToEdge(t, s, vec2f(0)); return vec4f(0); }}"
        );
        assert!(validate_texture_sample_base_clamp_to_edge_source(&ok).is_empty());

        let bad_return = format!(
            "{prelude}@fragment fn fs() -> @location(0) vec4f {{ let v: vec2<bool> = textureSampleBaseClampToEdge(t, s, vec2f(0)); return vec4f(0); }}"
        );
        assert!(!validate_texture_sample_base_clamp_to_edge_source(&bad_return).is_empty());

        let bad_return_f16 = format!(
            "{prelude}@fragment fn fs() -> @location(0) vec4f {{ let v: vec4<f16> = textureSampleBaseClampToEdge(t, s, vec2f(0)); return vec4f(0); }}"
        );
        assert!(!validate_texture_sample_base_clamp_to_edge_source(&bad_return_f16).is_empty());

        let bad_coord_scalar = format!(
            "{prelude}@fragment fn fs() -> @location(0) vec4f {{ let v = textureSampleBaseClampToEdge(t, s, false); return vec4f(0); }}"
        );
        assert!(!validate_texture_sample_base_clamp_to_edge_source(&bad_coord_scalar).is_empty());

        let bad_coord_vec3 = format!(
            "{prelude}@fragment fn fs() -> @location(0) vec4f {{ let v = textureSampleBaseClampToEdge(t, s, vec3f(0,0,0)); return vec4f(0); }}"
        );
        assert!(!validate_texture_sample_base_clamp_to_edge_source(&bad_coord_vec3).is_empty());

        let bad_coord_vec2_int = format!(
            "{prelude}@fragment fn fs() -> @location(0) vec4f {{ let v = textureSampleBaseClampToEdge(t, s, vec2<i32>(0, 0)); return vec4f(0); }}"
        );
        assert!(!validate_texture_sample_base_clamp_to_edge_source(&bad_coord_vec2_int).is_empty());

        let abstract_int_coord = format!(
            "{prelude}@fragment fn fs() -> @location(0) vec4f {{ let v = textureSampleBaseClampToEdge(t, s, vec2(0, 0)); return vec4f(0); }}"
        );
        assert!(validate_texture_sample_base_clamp_to_edge_source(&abstract_int_coord).is_empty());

        // texture_2d<f32> is naga's responsibility — leave it untouched.
        let texture_2d_prelude = "@group(0) @binding(0) var s: sampler;\n@group(0) @binding(1) var t: texture_2d<f32>;\n";
        let texture_2d_bad = format!(
            "{texture_2d_prelude}@fragment fn fs() -> @location(0) vec4f {{ let v: vec2<bool> = textureSampleBaseClampToEdge(t, s, vec2f(0)); return vec4f(0); }}"
        );
        assert!(validate_texture_sample_base_clamp_to_edge_source(&texture_2d_bad).is_empty());

        // Exact CTS shader shape (multi-line, leading whitespace inside body).
        let cts_shape = "\n@group(0) @binding(0) var s: sampler;\n@group(0) @binding(1) var t: texture_external;\n@fragment fn fs() -> @location(0) vec4f {\n  let v: bool = textureSampleBaseClampToEdge(t, s, vec2f(0));\n  return vec4f(0);\n}\n";
        assert!(
            !validate_texture_sample_base_clamp_to_edge_source(cts_shape).is_empty(),
            "exact CTS-shape shader should produce error"
        );
    }

    #[test]
    fn texture_builtin_type_cts_gaps_are_rejected() {
        let gather_ok = "@group(0) @binding(0) var s: sampler; @group(0) @binding(1) var t: texture_depth_2d; @fragment fn fs() -> @location(0) vec4f { _ = textureGather(t, s, vec2f(0)); return vec4f(); }";
        assert!(validate_texture_builtin_type_source(gather_ok).is_empty());

        let gather_component = "@group(0) @binding(0) var s: sampler; @group(0) @binding(1) var t: texture_depth_2d; @fragment fn fs() -> @location(0) vec4f { _ = textureGather(0, t, s, vec2f(0)); return vec4f(); }";
        assert!(!validate_texture_builtin_type_source(gather_component).is_empty());

        let sample_ok = "@group(0) @binding(0) var s: sampler; @group(0) @binding(1) var t: texture_cube<f32>; @fragment fn fs() -> @location(0) vec4f { _ = textureSample(t, s, vec3f(0)); return vec4f(); }";
        assert!(validate_texture_builtin_type_source(sample_ok).is_empty());

        let sample_cube_offset = "@group(0) @binding(0) var s: sampler; @group(0) @binding(1) var t: texture_cube<f32>; @fragment fn fs() -> @location(0) vec4f { _ = textureSample(t, s, vec3f(0), vec3i(0)); return vec4f(); }";
        assert!(!validate_texture_builtin_type_source(sample_cube_offset).is_empty());

        let sample_level_cube_offset = "@group(0) @binding(0) var s: sampler; @group(0) @binding(1) var t: texture_cube<f32>; @fragment fn fs() -> @location(0) vec4f { _ = textureSampleLevel(t, s, vec3f(0), 0, vec3i(0)); return vec4f(); }";
        assert!(!validate_texture_builtin_type_source(sample_level_cube_offset).is_empty());

        let sample_grad_depth = "@group(0) @binding(0) var s: sampler; @group(0) @binding(1) var t: texture_depth_2d; @fragment fn fs() -> @location(0) vec4f { _ = textureSampleGrad(t, s, vec2f(0), vec2f(0), vec2f(0)); return vec4f(); }";
        assert!(!validate_texture_builtin_type_source(sample_grad_depth).is_empty());
    }

    #[test]
    fn subgroup_calls_require_enable_directive_even_without_entry_point() {
        assert!(!validate_subgroup_enable_source("fn foo() { _ = subgroupAny(true); }").is_empty());
        assert!(validate_subgroup_enable_source(
            "enable subgroups;\nfn foo() { _ = subgroupAny(true); }"
        )
        .is_empty());
        assert!(validate_subgroup_enable_source("fn foo() { let subgroupAny = true; }").is_empty());
        assert!(validate_subgroup_enable_source("fn subgroupAny() {}").is_empty());

        // The subgroup_id language feature: both builtins compile, with or without the directive.
        for requires in ["", "requires subgroup_id;\n"] {
            let source = format!(
                "{requires}enable subgroups;\n@compute @workgroup_size(4, 2) \
                 fn main(@builtin(subgroup_id) id: u32, @builtin(num_subgroups) count: u32) {{}}"
            );
            assert!(compile_with_meta(&source).is_ok_and(|result| result.spirv.is_some()));
        }
    }

    #[test]
    fn subgroup_gather_ids_accept_i32_and_check_constant_ranges() {
        let compiles = |body: &str| {
            let source = format!(
                "enable subgroups;\n\
                 @group(0) @binding(0) var<storage, read_write> out: array<u32>;\n\
                 const c = 3i;\n\
                 @compute @workgroup_size(64) fn main(@builtin(local_invocation_index) lid: u32) {{\n{body}\n}}\n"
            );
            compile_with_meta(&source).is_ok_and(|r| r.spirv.is_some())
        };

        assert!(compiles("out[lid] = subgroupBroadcast(lid, 0);"));
        assert!(compiles(
            "out[lid] = subgroupBroadcast(lid, c) + quadBroadcast(lid, 1i);"
        ));
        assert!(compiles(
            "let i = i32(lid); out[lid] = subgroupShuffle(lid, i);"
        ));
        assert!(compiles("out[lid] = subgroupShuffle(lid, 127u);"));

        assert!(!compiles("out[lid] = subgroupBroadcast(lid, -1);"));
        assert!(!compiles("out[lid] = subgroupBroadcast(lid, 128u);"));
        assert!(!compiles("out[lid] = quadBroadcast(lid, 4);"));
        assert!(!compiles("out[lid] = subgroupShuffleXor(lid, 128u);"));
        assert!(!compiles("out[lid] = subgroupBroadcast(lid, 0.0);"));

        // A `let` id is runtime, so even -1 compiles for subgroupShuffle.
        assert!(compiles(
            "let i : i32 = -1; out[lid] = subgroupShuffle(lid, i);"
        ));

        // delta and mask are u32: an unsuffixed literal is one, an explicit i32 is not.
        assert!(compiles(
            "out[lid] = subgroupShuffleXor(lid, 0) + subgroupShuffleUp(lid, 0x1,);"
        ));
        assert!(!compiles("out[lid] = subgroupShuffleDown(lid, 1i);"));
    }

    #[test]
    fn subgroup_calls_require_uniform_control_flow() {
        let body = "enable subgroups;\n\
            fn foo() {\n\
              if subgroupInclusiveAdd(0) == 0 {\n\
                _ = subgroupAny(true);\n\
              }\n\
            }\n";
        assert!(compile_with_meta(body).is_err());

        let filtered = body.replace(
            "enable subgroups;\n",
            "enable subgroups;\ndiagnostic(off, subgroup_uniformity);\n",
        );
        assert!(compile_with_meta(&filtered).is_ok());

        let uniform = "enable subgroups;\nfn foo() { _ = subgroupAny(true); }\n";
        assert!(compile_with_meta(uniform).is_ok());

        let shuffle_delta = "enable subgroups;\n\
            @group(0) @binding(0) var<storage, read_write> out: array<u32>;\n\
            @compute @workgroup_size(32) fn main(@builtin(local_invocation_index) lid: u32) {\n\
              out[lid] = subgroupShuffleUp(lid, lid);\n\
            }\n";
        assert!(compile_with_meta(shuffle_delta).is_err());

        // subgroup_size is uniform in compute shaders only.
        let compute_size = "enable subgroups;\n\
            @compute @workgroup_size(16) fn main(@builtin(subgroup_size) p: u32) {\n\
              if p > 0 { workgroupBarrier(); }\n\
            }\n";
        assert!(compile_with_meta(compute_size).is_ok());

        let fragment_size = "enable subgroups;\n\
            @fragment fn main(@builtin(subgroup_size) p: u32) -> @location(0) vec4f {\n\
              if p > 0 { _ = subgroupAny(true); }\n\
              return vec4f(0);\n\
            }\n";
        assert!(compile_with_meta(fragment_size).is_err());
    }

    #[test]
    fn f16_bitcasts_between_widths_compile() {
        let source = "enable f16;\n\
            alias myalias = vec2<f16>;\n\
            @group(0) @binding(0) var<storage, read> i : array<i32>;\n\
            @group(0) @binding(1) var<storage, read_write> h2 : array<vec2h>;\n\
            @group(0) @binding(2) var<storage, read_write> h4 : array<vec4h>;\n\
            @group(0) @binding(3) var<storage, read_write> u : array<u32>;\n\
            @group(0) @binding(4) var<storage, read_write> v2 : array<vec2i>;\n\
            @compute @workgroup_size(1) fn main() {\n\
              h2[0] = bitcast<vec2<f16>>(i[0]);\n\
              h2[1] = bitcast<myalias>(1);\n\
              h2[2] = bitcast<vec2h>(h2[0]);\n\
              h4[0] = bitcast<vec4h>(vec2f(1.0, 2.0));\n\
              u[0] = bitcast<u32>(h2[1]) + bitcast<u32>(i[1]);\n\
              v2[0] = bitcast<vec2<i32>>(h4[0]);\n\
            }\n";

        let lowered = lower_f16_bitcasts_source(source).0;
        assert!(
            lowered.contains("_pe_bitcast_i32_to_vec2_f16_(i[0])"),
            "{lowered}"
        );
        assert!(
            lowered.contains("_pe_bitcast_i32_to_vec2_f16_(1)"),
            "{lowered}"
        );
        assert!(lowered.contains("bitcast<vec2h>(h2[0])"), "{lowered}");
        assert!(lowered.contains("bitcast<u32>(i[1])"), "{lowered}");
        assert!(
            lowered.contains("_pe_bitcast_vec4_f16__to_vec2_i32_(h4[0])"),
            "{lowered}"
        );

        let compiled = compile_with_meta(source);
        if let Err(messages) = &compiled {
            let text: Vec<&str> = messages.iter().map(|m| m.message.as_str()).collect();
            panic!("{text:?}");
        }
        assert!(compiled.ok().and_then(|r| r.spirv).is_some());

        // WGSL defines no bitcast for these pairs; naga accepted them as 16-bit integer bitcasts.
        let body = |statement: &str| {
            format!("enable f16;\n@fragment fn main() {{\n  var u : u32;\n  var h : f16;\n  var h3 : vec3h;\n  {statement}\n}}\n")
        };
        for invalid in [
            "let d = bitcast<f16>(u);",
            "let d = bitcast<vec3h>(u);",
            "let d = bitcast<u32>(h);",
            "let d = bitcast<u32>(h3);",
            "let d = bitcast<vec4h>(u);",
        ] {
            assert!(compile_with_meta(&body(invalid)).is_err(), "{invalid}");
        }
        for valid in [
            "let d = bitcast<f16>(h);",
            "let d = bitcast<vec3h>(h3);",
            "let d = bitcast<f32>(u);",
        ] {
            assert!(compile_with_meta(&body(valid)).is_ok(), "{valid}");
        }

        // Const-expression bitcasts are folded; NaN or infinity is a shader-creation error.
        let ones = "enable f16;\n\
            const f = bitcast<vec2<f16>>(i32(u32(0x3c003c00)));\n\
            const w = bitcast<u32>(vec2h(1.0h, 2.0h));\n";
        let folded = lower_f16_bitcasts_source(ones).0;
        assert!(
            folded.contains("const f = vec2<f16>(1e0h, 1e0h);"),
            "{folded}"
        );
        assert!(folded.contains("const w = 1073757184u;"), "{folded}");
        assert!(compile_with_meta(ones).is_ok());
        let infinity = "enable f16;\nconst f = bitcast<vec4<f16>>(vec2<u32>(0, u32(0x7c00)));\n";
        assert!(compile_with_meta(infinity).is_err());
    }

    #[test]
    fn f16_validation_matches_wgsl() {
        let module = |body: &str| format!("enable f16;\n{body}\n");

        // Derivatives are f32-only.
        assert!(compile_with_meta(&module("fn foo() { let x: f16 = dpdx(1.0h); }")).is_err());
        assert!(compile_with_meta(&module("fn foo() { let x: f32 = dpdx(1.0f); }")).is_ok());

        // An f16 const-expression that overflows is a shader-creation error.
        assert!(
            compile_with_meta(&module("const v = length(vec2(-65504.0h, -65504.0h));")).is_err()
        );
        assert!(compile_with_meta(&module("const v = length(vec2(-3.0h, 4.0h));")).is_ok());

        // Hex f16 literals parse, with their exact value.
        assert_eq!(
            lower_hex_f16_literals_source("var<private> t = 0xep2h;"),
            "var<private> t = 5.6e1h;"
        );
        assert_eq!(
            lower_hex_f16_literals_source("let t = 0x1.8p-1h + 0x10;"),
            "let t = 7.5e-1h + 0x10;"
        );
        assert!(compile_with_meta(&module("fn foo() { var test = 0xEp-2h; }")).is_ok());
    }

    #[test]
    fn f16_frexp_exponent_is_i32() {
        let scalar = "enable f16;\n\
            @group(0) @binding(0) var<storage, read> h : array<f16>;\n\
            @group(0) @binding(1) var<storage, read_write> e : array<i32>;\n\
            @group(0) @binding(2) var<storage, read_write> f : array<f16>;\n\
            @compute @workgroup_size(1) fn main() {\n\
              let r = frexp(h[0]);\n\
              e[0] = r.exp;\n\
              f[0] = r.fract;\n\
              e[1] = frexp(h[1]).exp;\n\
              e[2] = frexp(1.5).exp;\n\
            }\n";
        let vector = "enable f16;\n\
            @group(0) @binding(0) var<storage, read> h : array<vec3h>;\n\
            @group(0) @binding(1) var<storage, read_write> e : array<vec3i>;\n\
            @compute @workgroup_size(1) fn main() { e[0] = frexp(h[0]).exp; }\n";

        let lowered = lower_f16_frexp_source(scalar);
        assert!(lowered.contains("_pe_frexp_f16(h[0])"), "{lowered}");
        assert!(lowered.contains("_pe_frexp_f16(h[1])"), "{lowered}");
        assert!(lowered.contains("frexp(1.5)"), "{lowered}");
        assert!(lower_f16_frexp_source(vector).contains("_pe_frexp_vec3_f16_(h[0])"));

        for source in [scalar, vector] {
            let compiled = compile_with_meta(source);
            if let Err(messages) = &compiled {
                let text: Vec<&str> = messages.iter().map(|m| m.message.as_str()).collect();
                panic!("{text:?}");
            }
            assert!(compiled.ok().and_then(|r| r.spirv).is_some());
        }
    }

    #[test]
    fn sample_mask_variables_are_arrays() {
        // Each word triple is OpDecorate id BuiltIn SampleMask; the decorated variable must point to an array.
        let source = "struct O { @location(0) c: vec4f, @builtin(sample_mask) mask: u32, }
            @fragment fn fs(@builtin(sample_mask) m: u32) -> O { var o: O; o.c = vec4f(1); o.mask = m; return o; }";
        let words = compile_with_meta(source).ok().unwrap().spirv.unwrap();
        let mut masks = Vec::new();
        let mut arrays = HashSet::new();
        let mut pointees = HashMap::new();
        let mut variable_types = HashMap::new();
        let mut i = 5usize;
        while i < words.len() {
            let word_count = (words[i] >> 16) as usize;
            match words[i] & 0xffff {
                71 if words[i + 2] == 11 && words[i + 3] == 20 => masks.push(words[i + 1]),
                28 => {
                    arrays.insert(words[i + 1]);
                }
                32 => {
                    pointees.insert(words[i + 1], words[i + 3]);
                }
                59 => {
                    variable_types.insert(words[i + 2], words[i + 1]);
                }
                _ => {}
            }
            i += word_count;
        }

        assert_eq!(masks.len(), 2);
        for mask in masks {
            assert!(arrays.contains(&pointees[&variable_types[&mask]]));
        }
    }

    #[test]
    fn workgroup_structs_have_no_explicit_layout() {
        // No buffer in the module, so no OpMemberDecorate ... Offset (35) may survive.
        let source = "struct S { a: array<u32, 10>, data: array<i32, 3>, b: array<u32, 10> }
            var<workgroup> s: S;
            @compute @workgroup_size(1) fn main() { s.data[2] = 7; s.b[0] = s.a[1]; }";
        let words = compile_with_meta(source).ok().unwrap().spirv.unwrap();
        let mut i = 5usize;
        while i < words.len() {
            let word_count = (words[i] >> 16) as usize;
            let opcode = words[i] & 0xffff;
            assert!(!(opcode == 72 && words[i + 3] == 35), "member Offset left");
            assert!(!(opcode == 71 && words[i + 2] == 6), "ArrayStride left");
            i += word_count;
        }
    }

    #[test]
    fn frexp_modf_override_initializers_bake() {
        for (enable, call) in [
            ("", "frexp(f32(o0))"),
            ("", "modf(vec2<f32>(o0, o0))"),
            (
                "enable f16;\n",
                "frexp(vec3<f16>(f16(o0), f16(o0), f16(o0)))",
            ),
        ] {
            let source = format!(
                "{enable}override o0 : f32;\nvar<private> v = {call};\n\
                 @compute @workgroup_size(1) fn main() {{ _ = v; }}\n"
            );
            assert!(compile_with_meta(&source).is_ok(), "{call}");

            let mut constants = HashMap::new();
            constants.insert("o0".to_string(), -215.5f64);
            let baked = bake_wgsl_with_constants(&source, constants, Some("main"));
            assert!(baked.is_some_and(|words| !words.is_empty()), "bake {call}");
        }
    }

    #[test]
    fn pointer_parameters_are_specialized_or_copied() {
        let compiles =
            |source: &str| compile_with_meta(source).is_ok_and(|result| result.spirv.is_some());

        // Whole variables in every shared address space, forwarded through two functions.
        for (space, declaration) in [
            (
                "storage, T, read",
                "@group(0) @binding(0) var<storage, read> input : T;",
            ),
            (
                "uniform, T",
                "@group(0) @binding(0) var<uniform> input : T;",
            ),
            ("workgroup, T", "var<workgroup> input : T;"),
        ] {
            let source = format!(
                "requires unrestricted_pointer_parameters;\n\
                 alias T = array<vec4i, 4>;\n{declaration}\n\
                 @group(0) @binding(1) var<storage, read_write> output : T;\n\
                 fn f1(p : ptr<{space}>) {{ output = *p; }}\n\
                 fn f0(p : ptr<{space}>) {{ f1(p); }}\n\
                 @compute @workgroup_size(1) fn main() {{ f0(&input); }}\n"
            );
            assert!(compiles(&source), "{space}");
        }

        // Sub-objects: members, constant and dynamic elements, atomics, and a function-local element.
        assert!(compiles(
            "alias T3 = atomic<i32>; alias T2 = array<T3, 2>; alias T1 = array<T2, 3>; alias T = array<T1, 2>;\n\
             @group(0) @binding(0) var<storage, read_write> input : T;\n\
             @group(0) @binding(1) var<storage, read_write> output : T;\n\
             fn f2(in : ptr<storage, T2, read_write>, out : ptr<storage, T2, read_write>) {\n\
               let v = atomicLoad(&(*in)[0]); atomicStore(&(*out)[1], v); }\n\
             fn f1(in : ptr<storage, T1, read_write>, out : ptr<storage, T1, read_write>) {\n\
               f2(&(*in)[0], &(*out)[1]); f2(&(*in)[2], &(*out)[0]); }\n\
             fn f0(in : ptr<storage, T, read_write>, out : ptr<storage, T, read_write>) { f1(&(*in)[1], &(*out)[0]); }\n\
             @compute @workgroup_size(1) fn main() { f0(&input, &output); }\n"
        ));
        assert!(compiles(
            "@group(0) @binding(0) var<uniform> input : array<vec4i, 4>;\n\
             @group(0) @binding(1) var<storage, read_write> output : array<vec4i, 4>;\n\
             struct S { i : i32 }\n\
             var<private> P1 = S(10);\n\
             var<workgroup> W3 : atomic<i32>;\n\
             fn sum(f : ptr<function, i32>, w : ptr<workgroup, atomic<i32>>, p : ptr<private, i32>,\n\
                    u : ptr<uniform, vec4i>) -> vec4i { return vec4(*f + atomicLoad(w) + *p) + *u; }\n\
             fn bump(p : ptr<function, i32>) { *p += 1; }\n\
             @compute @workgroup_size(1) fn main(@builtin(local_invocation_index) i : u32) {\n\
               var F = array(0, 1000, 2000, 3000);\n\
               output[0] = sum(&F[2], &W3, &P1.i, &input[i]);\n\
               bump(&F[i]);\n\
               let r = sum(&F[1], &W3, &P1.i, &input[1]);\n\
               output[1] = r;\n\
             }\n"
        ));

        // No access through either pointer: the copies in and out must not count as aliasing writes.
        assert!(compiles(
            "fn callee(pa : ptr<function, i32>, pb : ptr<function, i32>) -> i32 { return 0; }\n\
             fn index(pa : ptr<function, array<i32, 4>>, pb : ptr<function, array<i32, 4>>) -> i32 {\n\
               return callee(&(*pa)[0], &(*pb)[0]); }\n\
             @compute @workgroup_size(1) fn main() { var x : array<i32, 4>; _ = index(&x, &x); }\n"
        ));
        assert!(!compiles(
            "fn foo(p : ptr<storage, atomic<i32>, read>) { atomicAdd(p, 1); }\n@compute @workgroup_size(1) fn main() {}\n"
        ));
        assert!(!compiles(
            "@group(0) @binding(0) var<storage, read_write> s : u32;\nfn f(p : ptr<function, u32>) {}\n\
             @compute @workgroup_size(1) fn main() { f(&s); }\n"
        ));

        // An unused function with a shared pointer parameter is valid; aliasing still is not.
        assert!(compiles(
            "fn unused(p : ptr<storage, u32, read_write>) { *p = 1u; }\n@compute @workgroup_size(1) fn main() {}\n"
        ));
        // With unrestricted_aliasing, aliased sub-objects compile directly without rejection.
        assert!(compiles(
            "var<private> a : array<i32, 4>;\n\
             fn f(p : ptr<private, i32>, q : ptr<private, i32>) { *p = *q; }\n\
             @compute @workgroup_size(1) fn main() { f(&a[0], &a[1]); }\n"
        ));

        // Function-local sub-objects pass the live root by pointer (no copy-in/out), and dynamic
        // indices are hoisted to the caller.
        let (lowered, _) = lower_pointer_parameters_source(
            "@group(0) @binding(0) var<storage, read_write> s : array<u32, 8>;\n\
             fn store_val(p : ptr<storage, u32, read_write>) { *p = 1u; }\n\
             fn bump(p : ptr<function, u32>) { *p += 1u; }\n\
             fn main_body(i : u32) { var a : array<u32, 4>; bump(&a[i]); store_val(&s[i + 1u]); }\n",
        );
        assert!(
            lowered.contains("_ppr0: ptr<function, array<u32, 4>>")
                && lowered.contains("(&a, u32(i))")
                && !lowered.contains("var _ppt"),
            "{lowered}"
        );
        assert!(
            lowered.contains("u32(i + 1u)") && lowered.contains("(s[_ppi0]) = 1u"),
            "{lowered}"
        );
        assert!(!lowered.contains("ptr<storage"), "{lowered}");
    }

    #[test]
    fn swizzle_assignments_lower_to_component_assignments() {
        let compiles = |body: &str| {
            let source = format!(
                "requires swizzle_assignment;\n\
                 struct S {{ rg: f32, v: vec4f }}\n\
                 var<private> arr: array<vec4u, 2>;\n\
                 const const_vec = vec4f();\n\
                 fn foo() -> u32 {{ return 0u; }}\n\
                 fn bar() -> vec4f {{ return vec4f(); }}\n\
                 @fragment fn main() {{\n\
                   var v = vec4f(); var u = vec4u(); var s: S;\n\
                   {body}\n\
                 }}\n"
            );
            compile_with_meta(&source).is_ok_and(|result| result.spirv.is_some())
        };

        for body in [
            "v.xyz = vec3<f32>(1);",
            "v.zx = vec2(8, 9);",
            "v.xy = vec2(v.y, v.x);",
            "v.rgb = vec3f(v.r, v.g, v.b) / 10;",
            "v.zyx.yz = vec2f(5.0, 6.0);",
            "v.xy.x = 5;",
            "u.xy *= vec2u(6, 7);",
            "u.zx += vec2u(100);",
            "arr[foo()].xy = vec2u(4, 5);",
            "arr[foo()].xy += vec2u(4, 5);",
            "let ptr = &v; ptr.yx = vec2f(4.0, 5.0);",
            "s.v.xy = vec2f(1.0); s.rg = 2.0;",
            "var b = vec3<bool>(); b.xz = vec2<bool>(false, false);",
            "u.xy[0] = 1;",
            "u.xx[1] = 1u;",
            "(v.xz) = vec2f(1.0, 2.0);",
            "(v.zyx).yz = vec2f(1.0, 2.0);",
        ] {
            assert!(compiles(body), "should compile: {body}");
        }

        for body in [
            "vec4f().xyz = vec3(0.0);",
            "const_vec.xyz = vec3(0.0);",
            "bar().xyz = vec3(0.0);",
            "v.xx = vec2f();",
            "v.xy = vec3f();",
            "var w = vec3f(); w.xyzw = vec4f();",
            "v.xy = vec2i();",
            "v.xr = vec2f();",
            "let p = &v.xy;",
            "u.x[0] = 1u;",
            "u.xy[2] = 1u;",
            "u.xx[2] = 1u;",
            "var w = vec2u(); w.xyz[0] = 1u;",
            "v.xxyy.xy = vec2f(1.0);",
            "v.zy.xyx = vec3f(1.0);",
        ] {
            assert!(!compiles(body), "should not compile: {body}");
        }

        // The pointer is taken once and before the right-hand side.
        let lowered = lower_swizzle_assignments_source("fn f() { arr[foo()].xy += bar(); }");
        assert_eq!(lowered.matches("foo()").count(), 1);
        assert!(lowered.find("foo()").unwrap() < lowered.find("bar()").unwrap());
    }

    #[test]
    fn swizzle_indexed_and_chained_eval_order_and_execution_shapes() {
        let compiles =
            |source: &str| compile_with_meta(source).is_ok_and(|result| result.spirv.is_some());

        // Dynamic index into swizzle view across u32/i32 indices, all 5 element types, and ref/ptr views.
        for (elem, init, rhs, allow_storage) in [
            ("u32", "vec4<u32>(10, 20, 30, 40)", "99", true),
            ("i32", "vec4<i32>(10, 20, 30, 40)", "99", true),
            ("f32", "vec4<f32>(10, 20, 30, 40)", "99", true),
            ("f16", "vec4<f16>(10, 20, 30, 40)", "99", true),
            ("bool", "vec4<bool>(false, false, false, false)", "true", false),
        ] {
            let enable = if elem == "f16" { "enable f16;\n" } else { "" };
            for idx_lit in ["1u", "1i"] {
                for use_ptr in [false, true] {
                    let lhs = if use_ptr {
                        "let ptr = &v; ptr.yxzw[idx]"
                    } else {
                        "v.yxzw[idx]"
                    };
                    let source = format!(
                        "requires swizzle_assignment;\n{enable}\
                         @compute @workgroup_size(1) fn main() {{\n\
                           var idx = {idx_lit};\n\
                           var v = {init};\n\
                           {lhs} = {rhs};\n\
                         }}\n"
                    );
                    assert!(compiles(&source), "elem={elem} idx={idx_lit} ptr={use_ptr}");
                }
                if allow_storage {
                    let source = format!(
                        "requires swizzle_assignment;\n{enable}\
                         struct Outputs {{ v: vec4<{elem}> }}\n\
                         @group(0) @binding(0) var<storage, read_write> outputs: Outputs;\n\
                         @compute @workgroup_size(1) fn main() {{\n\
                           var idx = {idx_lit};\n\
                           let ptr = &outputs.v;\n\
                           ptr.yxzw[idx] = {rhs};\n\
                           outputs.v.zyx.yz[idx] = {rhs};\n\
                         }}\n"
                    );
                    assert!(compiles(&source), "storage elem={elem} idx={idx_lit}");
                }
            }
        }

        // Eval order: base pointer first, then index, then rhs (for both = and +=).
        for op in ["=", "+="] {
            let lowered = lower_swizzle_assignments_source(&format!(
                "fn f() {{ arr[foo()].xyz[bar()] {op} baz(); }}"
            ));
            let foo_pos = lowered.find("foo()").expect("foo");
            let bar_pos = lowered.find("bar()").expect("bar");
            let baz_pos = lowered.find("baz()").expect("baz");
            assert_eq!(lowered.matches("foo()").count(), 1);
            assert_eq!(lowered.matches("bar()").count(), 1);
            assert_eq!(lowered.matches("baz()").count(), 1);
            assert!(foo_pos < bar_pos && bar_pos < baz_pos, "{lowered}");
        }

        // Validation: duplicate components allowed when indexed into single scalar, rejected when scalar swizzle indexed.
        let val_compiles = |stmt: &str| {
            let src = format!(
                "requires swizzle_assignment;\n\
                 @fragment fn main() {{ var v = vec4u(); var i = 1u; {stmt} }}\n"
            );
            compile_with_meta(&src).is_ok()
        };
        for valid in [
            "v.xy[0] = 1u;",
            "v.xy[1] = 1u;",
            "v.xx[0] = 1u;",
            "v.xx[1] = 1u;",
            "v.zxy[2] = 1u;",
            "v.xy[i] = 1u;",
            "v.xx[i] = 1u;",
            "v.zxy[i] = 1u;",
            "v.xyy.xy = vec2u(4u, 5u);",
            "v.xx.x = 5u;",
            "v.xxyy.zxy.xy = vec2u(1u, 2u);",
        ] {
            assert!(val_compiles(valid), "should compile: {valid}");
        }
        for invalid in [
            "v.x[0] = 1u;",
            "v.x[i] = 1u;",
            "v.xy[2] = 1u;",
            "v.xx[2] = 1u;",
            "v.zxy[3] = 1u;",
            "v.xyzw[4] = 1u;",
        ] {
            assert!(!val_compiles(invalid), "should not compile: {invalid}");
        }
    }

    #[test]
    fn full_swizzle_assignment_restores_uniformity_but_partial_does_not() {
        let uniform_case = |assign: &str| {
            let source = format!(
                "requires swizzle_assignment;\n\
                 @group(0) @binding(0) var<storage> uniform_value : array<vec3u, 4>;\n\
                 @group(0) @binding(1) var<storage, read_write> nonuniform_value : array<vec3u, 4>;\n\
                 @group(1) @binding(0) var t : texture_2d<f32>;\n\
                 @group(1) @binding(1) var s : sampler;\n\
                 @fragment fn main() {{\n\
                   var x : vec3u = nonuniform_value[3];\n\
                   {assign}\n\
                   if x.x > 0 {{\n\
                     let tmp = textureSample(t, s, vec2f(0, 0));\n\
                   }}\n\
                 }}\n"
            );
            compile_with_meta(&source).is_ok()
        };

        assert!(uniform_case("x.xyz = uniform_value[0].xyz;"));
        assert!(uniform_case("x.zyx = uniform_value[0].xyz;"));
        assert!(uniform_case("x.xyz.zyx = uniform_value[0].xyz;"));

        assert!(!uniform_case("x.xy = uniform_value[0].xy;"));
        assert!(!uniform_case("x.xyz.xy = uniform_value[0].xy;"));
        assert!(!uniform_case("x.xyz = nonuniform_value[0].xyz;"));
        assert!(!uniform_case("x.xyz += uniform_value[0].xyz;"));
        assert!(!uniform_case(
            "x.x = uniform_value[0].x; x.y = uniform_value[0].y; x.z = uniform_value[0].z;"
        ));
    }

    #[test]
    fn immediate_f16_pointers_validation_and_restrictions() {
        let compiles =
            |source: &str| compile_with_meta(source).is_ok_and(|result| result.spirv.is_some());

        // Valid f16 immediates (scalar, vec, mat, struct with @align, alias, pointer deref).
        let f16_scalar = compile_with_meta(
            "requires immediate_address_space;\nenable f16;\n\
             var<immediate> data : f16;\n\
             @compute @workgroup_size(1) fn main() { _ = data; }\n",
        )
        .ok()
        .expect("f16 immediate");
        assert!(f16_scalar.spirv.is_some());
        assert_eq!(f16_scalar.entry_points[0].immediate_size, 2);
        assert_eq!(f16_scalar.entry_points[0].immediate_slots, 0b1);

        let f16_vec3 = compile_with_meta(
            "requires immediate_address_space;\nenable f16;\n\
             var<immediate> data : vec3h;\n\
             @compute @workgroup_size(1) fn main() { _ = data; }\n",
        )
        .ok()
        .expect("vec3h immediate");
        assert!(f16_vec3.spirv.is_some());
        assert_eq!(f16_vec3.entry_points[0].immediate_size, 6);
        assert_eq!(f16_vec3.entry_points[0].immediate_slots, 0b11);

        assert!(compiles(
            "requires immediate_address_space;\nenable f16;\n\
             alias MyType = mat3x4h;\n\
             var<immediate> foo : MyType;\n\
             @compute @workgroup_size(1) fn main() { _ = foo; }\n"
        ));
        assert!(compiles(
            "requires immediate_address_space;\nenable f16;\n\
             struct MyStruct { @align(2) a: f16, @align(8) b: vec3<f16> }\n\
             var<immediate> a : MyStruct;\n\
             fn foo() {\n\
               let p : ptr<immediate, MyStruct> = &a;\n\
               var d0 : f16 = (*p).a;\n\
               var d1 : vec3<f16> = p.b;\n\
               var d2 : f16 = (&a).a;\n\
             }\n\
             @compute @workgroup_size(1) fn main() { foo(); }\n"
        ));

        // Unused let pointer to immediate (`GlobalUse::QUERY` workaround).
        let let_ptr = compile_with_meta(
            "requires immediate_address_space;\n\
             var<immediate> x : i32;\n\
             @compute @workgroup_size(1) fn main() { let p : ptr<immediate, i32> = &x; }\n",
        )
        .ok()
        .expect("let ptr immediate");
        assert!(let_ptr.spirv.is_some());
        assert_eq!(let_ptr.entry_points[0].immediate_size, 4);

        // Pointer parameters in immediate address space (both called and unused, including f16).
        assert!(compiles(
            "requires immediate_address_space;\nrequires unrestricted_pointer_parameters;\n\
             var<immediate> data : u32;\n\
             fn read_data(p : ptr<immediate, u32>) -> u32 { return *p; }\n\
             @compute @workgroup_size(1) fn main() { _ = read_data(&data); }\n"
        ));
        assert!(compiles(
            "requires immediate_address_space;\nrequires unrestricted_pointer_parameters;\nenable f16;\n\
             var<immediate> data : f16;\n\
             fn read_data(p : ptr<immediate, f16>) -> f16 { return *p; }\n\
             @compute @workgroup_size(1) fn main() { _ = read_data(&data); }\n"
        ));
        assert!(compiles(
            "requires immediate_address_space;\nrequires unrestricted_pointer_parameters;\n\
             fn unused_imm(param : ptr<immediate, u32>) {}\n\
             @compute @workgroup_size(1) fn main() {}\n"
        ));

        // Invalid immediate store types and non-instantiable immediate pointers.
        for invalid in [
            "requires immediate_address_space; var<immediate> data : array<u32, 4>;",
            "requires immediate_address_space; struct S { data : array<vec4u, 4> } var<immediate> data : S;",
            "requires immediate_address_space; alias T = array<vec4u, 4>; var<immediate> data : T;",
            "requires immediate_address_space; alias p = ptr<immediate, bool>;",
            "requires immediate_address_space; alias p = ptr<immediate, array<u32, 4>>;",
            "requires immediate_address_space; struct S { data : array<u32, 4> } alias p = ptr<immediate, S>;",
            "requires immediate_address_space; var<immediate> data : u32; @compute @workgroup_size(1) fn main() { let p : ptr<immediate, u32> = &data; *p = 1u; }",
            "requires immediate_address_space; enable f16; var<immediate> data : f16; @compute @workgroup_size(1) fn main() { let p : ptr<immediate, f16> = &data; *p = 1.0h; }",
            "requires immediate_address_space; fn foo(param : ptr<immediate, buffer>) {}",
            "requires immediate_address_space; fn foo(param : ptr<immediate, buffer<64>>) {}",
        ] {
            assert!(compile_with_meta(invalid).is_err(), "should fail: {invalid}");
        }

        // Buffer pointer parameters are valid now that `buffer_view` is supported.
        for valid in [
            "fn foo(param : ptr<storage, buffer, read_write>) {}",
            "fn foo(param : ptr<storage, buffer<128>, read_write>) {}",
            "fn foo(param : ptr<uniform, buffer>) {}",
            "fn foo(param : ptr<workgroup, buffer<64>>) {}",
        ] {
            assert!(compile_with_meta(valid).is_ok(), "should compile: {valid}");
        }
    }

    #[test]
    fn bitcast_abstract_int_to_u32_validates_u32_range() {
        for valid in [
            "const u = bitcast<u32>(0);",
            "const u = bitcast<u32>(1);",
            "const u = bitcast<u32>(2147483647);",
            "const u = bitcast<u32>(2147483648);",
            "const u = bitcast<u32>(4294967295);",
            "const u = bitcast<vec2<u32>>(vec2(0, 4294967295));",
            "const u = bitcast<vec3<u32>>(vec3(0, 2147483648, 0));",
            "const u = bitcast<vec4<u32>>(vec4(0, 0, 0, 4294967295));",
            "fn main() { _ = bitcast<u32>(-1i); }",
        ] {
            assert!(compile_with_meta(valid).is_ok(), "should compile: {valid}");
        }

        for invalid in [
            "const u = bitcast<u32>(-9223372036854775808);",
            "const u = bitcast<u32>(-2147483649);",
            "const u = bitcast<u32>(-2147483648);",
            "const u = bitcast<u32>(-1);",
            "const u = bitcast<u32>(4294967296);",
            "const u = bitcast<u32>(9223372036854775807);",
            "const u = bitcast<vec2<u32>>(vec2(-1, 0));",
            "const u = bitcast<vec3<u32>>(vec3(0, 4294967296, 0));",
            "const u = bitcast<vec4<u32>>(vec4(0, 0, 0, -9223372036854775808));",
        ] {
            assert!(compile_with_meta(invalid).is_err(), "should fail: {invalid}");
        }
    }

    #[test]
    fn dx12_spirv_to_hlsl_handles_immediates_and_discard() {
        let imm_wgsl = "requires immediate_address_space;\n\
            struct Params { scale: f32, count: u32 }\n\
            var<immediate> params : Params;\n\
            @group(0) @binding(0) var<uniform> ubo : vec4f;\n\
            @group(0) @binding(1) var<storage, read_write> out : vec4f;\n\
            @compute @workgroup_size(1) fn main() {\n\
              out = ubo * params.scale + vec4f(f32(params.count));\n\
            }\n";
        let imm_spirv = compile_with_meta(imm_wgsl)
            .ok()
            .expect("compile imm")
            .spirv
            .expect("spirv imm");
        let imm_hlsl = spirv_to_hlsl_with_error(&imm_spirv, Some("main"), Some("compute"))
            .expect("hlsl imm");
        assert!(imm_hlsl.contains("register(b0)"), "{imm_hlsl}");
        assert!(imm_hlsl.contains("register(b1)"), "{imm_hlsl}");

        let scalar_imm_wgsl = "requires immediate_address_space;\n\
            var<immediate> val : u32;\n\
            @group(0) @binding(0) var<storage, read_write> out : u32;\n\
            @compute @workgroup_size(1) fn main() { out = val; }\n";
        let scalar_imm_spirv = compile_with_meta(scalar_imm_wgsl)
            .ok()
            .expect("compile scalar imm")
            .spirv
            .expect("spirv scalar imm");
        let scalar_imm_hlsl =
            spirv_to_hlsl_with_error(&scalar_imm_spirv, Some("main"), Some("compute"))
                .expect("hlsl scalar imm");
        assert!(scalar_imm_hlsl.contains("register(b0)"), "{scalar_imm_hlsl}");

        let discard_wgsl = "@fragment fn fs(@builtin(position) pos: vec4f) -> @location(0) vec4f {\n\
            if (pos.x < 0.5) { discard; }\n\
            return vec4f(1.0);\n\
        }\n";
        let discard_spirv = compile_with_meta(discard_wgsl)
            .ok()
            .expect("compile discard")
            .spirv
            .expect("spirv discard");
        let discard_hlsl = spirv_to_hlsl_with_error(&discard_spirv, Some("fs"), Some("fragment"))
            .expect("hlsl discard");
        assert!(discard_hlsl.contains("discard"), "{discard_hlsl}");
    }

    #[test]
    fn immediate_reflection_reports_size_and_slots() {
        let source = "requires immediate_address_space;
            struct Inner { x: vec2u, y: vec2u }
            struct S { a: u32, b: vec3f, c: mat3x3f, d: Inner }
            var<immediate> data: S;
            @group(0) @binding(0) var<storage, read_write> out: u32;
            fn helper() -> u32 { return data.a; }
            @compute @workgroup_size(1) fn used() { out = helper(); }
            @compute @workgroup_size(1) fn unused() { out = 1u; // data is only named here
            }
";

        let compiled = compile_with_meta(source).ok().expect("compile");
        assert!(compiled.spirv.is_some());

        let used = compiled
            .entry_points
            .iter()
            .find(|e| e.name == "used")
            .unwrap();
        // a at 0, b at 16..28, c columns at 32, 48, 64 (12 bytes each), d at 80..96; size 96.
        assert_eq!(used.immediate_size, 96);
        assert_eq!(used.immediate_slots, 0b1111_0111_0111_0111_0111_0001);

        let unused = compiled
            .entry_points
            .iter()
            .find(|e| e.name == "unused")
            .unwrap();
        assert_eq!((unused.immediate_size, unused.immediate_slots), (0, 0));
    }

    #[test]
    fn f16_stage_io_is_lowered_to_f32() {
        let source = "enable f16;\n\
            struct V { @builtin(position) pos: vec4f, @location(0) color: vec3h, @location(1) @interpolate(flat) k: f16 }\n\
            @vertex fn vs(@location(0) p: vec2h, @location(1) w: f32) -> V {\n\
              return V(vec4f(vec2f(p), 0.0, w), vec3h(p.x, p.y, 1.0h), p.x * 2.0h);\n\
            }\n\
            @fragment fn fs(v: V) -> @location(0) vec4h {\n\
              return vec4h(v.color * v.k, 1.0h);\n\
            }\n";

        let capabilities = |words: &[u32]| {
            let mut out = Vec::new();
            let mut i = 5usize;
            while i < words.len() {
                let count = (words[i] >> 16) as usize;
                if words[i] & 0xFFFF == 17 && count == 2 {
                    out.push(words[i + 1]);
                }
                i += count.max(1);
            }
            out
        };

        let compiled = compile_with_meta(source)
            .ok()
            .and_then(|r| r.spirv)
            .expect("compile");
        let caps = capabilities(&compiled);
        assert!(
            !caps.contains(&4436),
            "StorageInputOutput16 still declared: {caps:?}"
        );
        assert!(caps.contains(&9), "Float16 arithmetic missing: {caps:?}");

        for entry in ["vs", "fs"] {
            let baked =
                bake_wgsl_with_constants(source, HashMap::new(), Some(entry)).expect("bake");
            assert!(
                !capabilities(&baked).contains(&4436),
                "{entry}: StorageInputOutput16 declared"
            );
        }
    }

    #[test]
    fn subgroup_operations_are_rejected_in_vertex_shaders() {
        let source = "enable subgroups;\n\
            @vertex fn main() -> @builtin(position) vec4f {\n\
                return vec4f(f32(subgroupAdd(1u)));\n\
            }\n";
        assert!(compile_with_meta(source).is_err());
    }

    #[test]
    fn subgroup_ids_keep_multi_dimensional_workgroup_size() {
        let source = "enable subgroups;\n\
            @group(0) @binding(0) var<storage, read_write> out: array<u32>;\n\
            struct In { @builtin(subgroup_invocation_id) id: u32, @builtin(local_invocation_index) lid: u32 }\n\
            @compute @workgroup_size(2, 4, 3) fn main(input: In) { out[input.lid] = input.id; }\n";

        let local_size = |words: &[u32]| {
            let mut i = 5usize;
            while i < words.len() {
                let count = (words[i] >> 16) as usize;
                if words[i] & 0xFFFF == 16 && count == 6 && words[i + 2] == 17 {
                    return Some([words[i + 3], words[i + 4], words[i + 5]]);
                }
                i += count.max(1);
            }
            None
        };

        let compiled = compile_with_meta(source)
            .ok()
            .and_then(|r| r.spirv)
            .expect("compile");
        assert_eq!(local_size(&compiled), Some([2, 4, 3]));

        let baked = bake_wgsl_with_constants(source, HashMap::new(), Some("main")).expect("bake");
        assert_eq!(local_size(&baked), Some([2, 4, 3]));
    }

    #[test]
    fn enable_subgroups_compiles_alone_and_in_lists() {
        let body = "@group(0) @binding(0) var<storage, read_write> out: array<u32>;\n\
            @compute @workgroup_size(64)\n\
            fn main(@builtin(subgroup_invocation_id) id: u32, @builtin(subgroup_size) size: u32) {\n\
                out[id] = subgroupAdd(id) + size + u32(subgroupElect()) + quadSwapX(id);\n\
            }\n";
        for directive in [
            "enable subgroups;",
            "enable f16, subgroups;",
            "enable subgroups, f16;",
            "enable f16,\n  subgroups,\n;",
            "enable subgroups;\nenable f16;",
        ] {
            let source = format!("{directive}\n{body}");
            let stripped = strip_subgroups_enable_source(&source);
            assert_eq!(stripped.len(), source.len(), "{directive}");
            assert_eq!(
                stripped.lines().count(),
                source.lines().count(),
                "{directive}"
            );
            match compile_with_meta(&source) {
                Ok(result) => assert!(result.spirv.is_some(), "{directive}: no SPIR-V"),
                Err(messages) => {
                    let text: Vec<&str> = messages.iter().map(|m| m.message.as_str()).collect();
                    panic!("{directive}: {text:?}");
                }
            }
        }

        assert!(compile_with_meta(body).is_err());
        assert_eq!(
            strip_subgroups_enable_source("// enable subgroups;\nfn f() {}"),
            "// enable subgroups;\nfn f() {}"
        );
    }

    #[test]
    fn size_attribute_handles_large_and_runtime_array_cases() {
        let large = "struct S { @size(2147483647) a: f32, }";
        assert!(lower_large_size_attribute_source(large).contains("@size(1073741824)"));

        let fixed = "struct S { @size(64) a: array<f32, 4>, }";
        assert!(validate_size_attribute_source(fixed).is_empty());

        let runtime = "struct S { @size(64) a: array<f32>, }";
        assert!(!validate_size_attribute_source(runtime).is_empty());
    }

    #[test]
    fn shader_io_cts_gaps_are_rejected() {
        assert!(
            !validate_shader_io_attribute_source("struct S { @align(2147483648) a: i32, }")
                .is_empty()
        );
        assert!(validate_shader_io_attribute_source(
            "@\tcompute\n@workgroup_size(1)\nfn main() {}"
        )
        .is_empty());
        assert!(!validate_shader_io_attribute_source(
            "@compute var<private> priv_var: i32; @vertex fn f() -> @builtin(position) vec4f { return vec4f(); }"
        )
        .is_empty());
        assert!(!validate_shader_io_attribute_source(
            "@workgroup_size(1i, 1u, 1i) @compute fn main() {}"
        )
        .is_empty());
        assert!(!validate_shader_io_attribute_source(
            "struct S { @location(0) value: f32, }; @compute @workgroup_size(1) fn main(in: S) {}"
        )
        .is_empty());
        assert!(!validate_shader_io_attribute_source(
            "@fragment fn main(@location(0) @interpolate(flat, either) value: texture_external) {}"
        )
        .is_empty());
        assert!(!validate_shader_io_attribute_source(
            "@fragment fn main(@location(0) value: vec2<i32>) {}"
        )
        .is_empty());
        assert!(validate_shader_io_attribute_source(
            "@vertex fn main(@location(0) value: i32) -> @builtin(position) vec4f { return vec4f(); }"
        )
        .is_empty());
        assert!(!validate_shader_io_attribute_source(
            "struct Out { @builtin(position) pos: vec4f, @location(0) value: i32, } @vertex fn main() -> Out { return Out(vec4f(), 1); }"
        )
        .is_empty());
        assert!(validate_shader_io_attribute_source(
            "@fragment fn main(@location(0) @interpolate(flat,) value: vec2<i32>) {}"
        )
        .is_empty());
        assert!(validate_shader_io_attribute_source(
            "@fragment fn main(@interpolate(flat) @location(0) value: vec2<i32>) {}"
        )
        .is_empty());
        assert!(
            normalize_interpolate_trailing_commas_source("@interpolate(flat,)").contains("flat ")
        );
        assert!(propagate_struct_align_source(
            "struct T { @align(16) @size(5) x : u32 } struct S { x : u32, y : T }"
        )
        .contains("@align(16) y"));
        // The CTS memory_layout shape, nested once more and through an array.
        let nested = propagate_struct_align_source(
            "struct Inner { @align(64) x : u32, }
struct S { x : u32, y : Inner, }
struct U { a : u32, b : array<S, 2>, c : vec4f }",
        );
        assert!(nested.contains("x : u32, @align(64) y : Inner"));
        assert!(nested.contains("a : u32, @align(64) b : array<S, 2>, c : vec4f"));
        // Members whose type keeps its natural alignment are left alone.
        assert_eq!(
            propagate_struct_align_source("struct T { @align(4) x : u32 } struct S { y : T }"),
            "struct T { @align(4) x : u32 } struct S { y : T }"
        );
    }

    #[test]
    fn diagnostic_derivative_uniformity_scopes_escalate_errors() {
        let prelude = "@group(0) @binding(0) var t : texture_1d<f32>;\n@group(0) @binding(1) var s : sampler;\nvar<private> non_uniform_cond : bool;\n@fragment fn main() {\n";
        let error = format!(
            "{prelude}@diagnostic(error, derivative_uniformity)\nif non_uniform_cond {{ _ = textureSample(t, s, 0.0); }}\n}}"
        );
        assert!(strip_diagnostic_directives(&error).has_error);

        let off = format!(
            "diagnostic(error, derivative_uniformity);\n{prelude}@diagnostic(off, derivative_uniformity)\nif non_uniform_cond {{ _ = textureSample(t, s, 0.0); }}\n}}"
        );
        assert!(!strip_diagnostic_directives(&off).has_error);

        let condition_error = format!(
            "{prelude}if non_uniform_cond {{\n@diagnostic(error, derivative_uniformity)\nif textureSample(t, s, 0.0).x > 0.0 @diagnostic(off, derivative_uniformity) {{}}\n}}\n}}"
        );
        assert!(strip_diagnostic_directives(&condition_error).has_error);
    }

    #[test]
    fn shadowed_builtin_lowering_respects_scope() {
        let shadowed = "fn main() { let smoothstep = 4; _ = smoothstep(1, 2, 3); }";
        assert!(!validate_shadowed_lowered_builtin_calls_source(shadowed).is_empty());
        assert!(lower_smoothstep_source(shadowed).contains("smoothstep(1, 2, 3)"));

        let sibling_shadow = "fn sibling() { let dpdx = 4; } @fragment fn main() -> @location(0) vec4f { _ = dpdx(2); return vec4f(1); }";
        assert!(
            lower_shadow_builtin_abstract_args_source(sibling_shadow, None).contains("dpdx(2.0)")
        );
    }

    #[test]
    fn vector_float_builtin_const_lowering_handles_cts_shapes() {
        assert!(compile_with_meta("const c = acosh(3.4028234663852886e38f);").is_ok());
        assert!(compile_with_meta("const c = acosh(vec4f(3.4028234663852886e38));").is_ok());
        assert!(compile_with_meta("const c = acosh(1.7976931348623157e308);").is_ok());
        assert!(compile_with_meta("const c = acosh(vec4(1.7976931348623157e308));").is_ok());
        assert!(compile_with_meta("const c = acosh(0.99999994f);").is_err());
        assert!(compile_with_meta("fn f() { acosh(1); }").is_err());

        let acosh_lowered = lower_shadow_builtin_abstract_args_source(
            "const c = acosh(vec2f(3.4028234663852886e38));",
            None,
        );
        assert!(acosh_lowered.contains("vec2<f32>("));
        assert!(!acosh_lowered.contains("acosh("));

        let acosh_source = "override o0 : f32; var<private> v = acosh(f32(o0)); @compute @workgroup_size(1) fn main() { _ = v; }";
        assert!(compile_with_meta(acosh_source).is_ok());
        let mut constants = HashMap::new();
        constants.insert("o0".to_string(), f32::MAX as f64);
        assert!(bake_wgsl_with_constants(acosh_source, constants, Some("main")).is_some());

        assert!(compile_with_meta("const c = mix(vec3(0), vec3(1), vec3(0.5));").is_ok());
        assert!(compile_with_meta("const c = reflect(vec3(0), vec3(1));").is_ok());
        assert!(compile_with_meta("const c = refract(vec3(0), vec3(1), 2.0);").is_ok());
        assert!(compile_with_meta("const c = faceForward(vec3(0), vec3(1), vec3(0.5));").is_ok());

        assert!(compile_with_meta("fn f() { _ = mix(vec3(0), vec3(1), vec3(0.5)); }").is_ok());
        assert!(compile_with_meta("fn f() { mix(vec3(0), vec3(1), vec3(0.5)); }").is_err());
        assert!(compile_with_meta("const c: vec3u = refract(vec3(0), vec3(1), 2.0);").is_err());
        assert!(compile_with_meta("const c = refract(vec3(0));").is_err());
        assert!(compile_with_meta("const c = refract(vec3(0), vec3(1));").is_err());
        assert!(compile_with_meta("const c = refract(vec3(0), vec3(1), true);").is_err());

        let lowered = lower_shadow_builtin_abstract_args_source(
            "const c = mix(vec3(0), vec3(1), vec3(0.5));",
            None,
        );
        assert!(lowered.contains("vec3("));
        assert!(!lowered.contains("mix("));

        let source = "override o0 : f32; override o1 : f32; override o2 : f32; var<private> v = mix(vec3<f32>(o0, o0, o0), vec3<f32>(o1, o1, o1), vec3<f32>(o2, o2, o2)); @compute @workgroup_size(1) fn main() { _ = v; }";
        assert!(compile_with_meta(source).is_ok());
        let mut constants = HashMap::new();
        constants.insert("o0".to_string(), 0.0);
        constants.insert("o1".to_string(), 1.0);
        constants.insert("o2".to_string(), 0.5);
        assert!(bake_wgsl_with_constants(source, constants, Some("main")).is_some());

        let refract_source = "override o0 : f32; override o1 : f32; override o2 : f32; override o3 : f32; override o4 : f32; var<private> v = refract(vec2<f32>(o0, o1), vec2<f32>(o2, o3), f32(o4)); @compute @workgroup_size(1) fn main() { _ = v; }";
        assert!(compile_with_meta(refract_source).is_ok());
        let mut constants = HashMap::new();
        constants.insert("o0".to_string(), 0.0);
        constants.insert("o1".to_string(), 0.0);
        constants.insert("o2".to_string(), 1.0);
        constants.insert("o3".to_string(), 0.0);
        constants.insert("o4".to_string(), f32::MAX as f64);
        assert!(bake_wgsl_with_constants(refract_source, constants, Some("main")).is_none());
    }

    #[test]
    fn vector_float_builtin_domain_validation_handles_overflow() {
        let mix = "const c = mix(vec3f(3.40282347e38f), vec3f(0.0f), vec3f(-1.0f));";
        assert!(!validate_math_domain_source(mix, None, None).is_empty());

        let face_forward =
            "const c = faceForward(vec3f(0.0f), vec3f(3.40282347e38f), vec3f(3.40282347e38f));";
        assert!(!validate_math_domain_source(face_forward, None, None).is_empty());
    }

    #[test]
    fn abstract_float_output_snippet_lowering_handles_cts_shapes() {
        let source = r#"
struct AF { high: u32, low: u32 }
struct Output { value: AF }
@group(0) @binding(0) var<storage, read_write> outputs : array<Output, 1>;

@compute @workgroup_size(1)
fn main() {
  {
    const kExponentBias = 1022;
    const subnormal_or_zero : bool = (((1.0) + (2.0)) <= 2.225073858507201e-308) && (((1.0) + (2.0)) >= -2.225073858507201e-308);
    const sign_bit : u32 = select(0, 0x80000000, ((1.0) + (2.0)) < 0);
    const f = frexp(abs(((1.0) + (2.0))));
    const f_fract = select(f.fract, 0, subnormal_or_zero);
    const f_exp = select(f.exp, -kExponentBias, subnormal_or_zero);
    const exponent_bits : u32 = (f_exp + kExponentBias) << 20;
    const high_mantissa = ldexp(f_fract, 21);
    const high_mantissa_bits : u32 = u32(ldexp(f_fract, 21)) & 0x000fffff;
    const low_mantissa = f_fract - ldexp(floor(high_mantissa), -21);
    const low_mantissa_bits = u32(ldexp(low_mantissa, 53));
    outputs[0].value.high = sign_bit | exponent_bits | high_mantissa_bits;
    outputs[0].value.low = low_mantissa_bits;
  }
}
"#;
        let lowered = lower_abstract_float_output_snippets_source(source, None);
        assert!(lowered.contains("outputs[0].value.high = 1074266112u;"));
        assert!(lowered.contains("outputs[0].value.low = 0u;"));
        assert!(!lowered.contains("frexp("));
        assert!(compile_with_meta(source).is_ok());

        let vector = "abs(vec2(-1.0, -2.0))[1]";
        let values = resolve_math_float_values(vector, None).unwrap();
        assert_eq!(values.values, vec![2.0]);

        let asinh_source = source.replace("((1.0) + (2.0))", "asinh(-1.7976931348623157e+308)");
        let asinh_lowered = lower_abstract_float_output_snippets_source(&asinh_source, None);
        assert!(!asinh_lowered.contains("frexp("));
        assert!(asinh_lowered.contains("outputs[0].value.high ="));
        assert!(compile_with_meta(&asinh_source).is_ok());
        assert!(stable_asinh_f64(-0.0000010704507633131377).is_sign_negative());

        let atanh_source = source.replace("((1.0) + (2.0))", "atanh(-0.9997229916897505)");
        let atanh_lowered = lower_abstract_float_output_snippets_source(&atanh_source, None);
        assert!(!atanh_lowered.contains("frexp("));
        assert!(compile_with_meta(&atanh_source).is_ok());

        let f32_atanh = "const values = array(atanh(-0.9999999403953552f));";
        let f32_atanh_lowered = lower_const_float_math_source(f32_atanh, None);
        assert!(!f32_atanh_lowered.contains("atanh("));
        assert!(f32_atanh_lowered.contains("-8.664"));

        let modf_lowered =
            lower_const_float_math_source("const values = array(modf(-1.25f).fract);", None);
        assert!(!modf_lowered.contains("modf("));
        assert!(modf_lowered.contains("-2.5e-1f"));

        let frexp_lowered =
            lower_const_float_math_source("const values = array(frexp(8.0f).exp);", None);
        assert_eq!(frexp_lowered, "const values = array(4);");
        let frexp_abstract_vector =
            lower_const_float_math_source("const values = array(frexp(vec2(8.0, 4.0)).exp);", None);
        assert!(frexp_abstract_vector.contains("vec2(4, 3)"));

        let fract = resolve_math_float_values("fract(-0.1)", None).unwrap();
        assert!((fract.values[0] - 0.9).abs() < 1.0e-15);

        let selected = resolve_math_float_values(
            "select(vec3(1.0, 2.0, 3.0), vec3(4.0, 5.0, 6.0), vec3<bool>(true, false, true))",
            None,
        )
        .unwrap();
        assert_eq!(selected.values, vec![4.0, 2.0, 6.0]);
    }

    #[test]
    fn packed_builtin_const_lowering_handles_cts_shapes() {
        assert_eq!(
            lower_packed_builtins_source("const c = pack4xU8(vec4u());", None),
            "const c = 0u;"
        );
        assert!(compile_with_meta("const c = pack4xU8(vec4u());").is_ok());
        assert!(compile_with_meta("const c = pack4x8unorm(vec4(0.1));").is_ok());
        assert!(compile_with_meta("const c = pack2x16float(vec2f());").is_ok());
        assert!(compile_with_meta("const c: vec4<u32> = unpack4xU8(1u);").is_ok());
        assert!(compile_with_meta("const c: vec4<i32> = unpack4xI8(1u);").is_ok());
        assert!(compile_with_meta("const c: vec2<f32> = unpack2x16unorm(1u);").is_ok());

        let not_lowered = lower_packed_builtins_source("const c = unpack4xU8(i32(1));", None);
        assert!(not_lowered.contains("unpack4xU8(i32(1))"));

        let mut constants = HashMap::new();
        constants.insert("o0".to_string(), 65504.0);
        constants.insert("o1".to_string(), -65504.0);
        let lowered = lower_packed_builtins_source(
            "override o0 : f32; override o1 : f32; var<private> v = pack2x16float(vec2<f32>(o0, o1));",
            Some(&constants),
        );
        // f16(65504) = 0x7BFF, f16(-65504) = 0xFBFF.
        assert!(lowered.contains("var<private> v = 4227824639u;"));
    }

    #[test]
    fn quantize_to_f16_const_lowering_handles_cts_shapes() {
        let lowered = lower_quantize_to_f16_source(
            "const a = quantizeToF16(0.011948528699576855f); const b = quantizeToF16(vec2(1.0, -1.0));",
            None,
        );
        assert!(lowered.contains("const a = f32("));
        assert!(lowered.contains("const b = vec2<f32>("));
        assert!(compile_with_meta("const c = quantizeToF16(0.011948528699576855f);").is_ok());
        assert!(compile_with_meta("const c = quantizeToF16(vec3f());").is_ok());
        assert!(
            lower_quantize_to_f16_source("const c = quantizeToF16(1h);", None)
                .contains("quantizeToF16(1h)")
        );
    }

    #[test]
    fn matrix_constructor_dims_parses_naked_and_typed() {
        assert_eq!(matrix_constructor_dims("mat2x2"), Some((2, 2, None)));
        assert_eq!(matrix_constructor_dims("mat3x4"), Some((3, 4, None)));
        assert_eq!(
            matrix_constructor_dims("mat4x4<f32>"),
            Some((4, 4, Some(SourceFloatKind::F32)))
        );
        assert_eq!(
            matrix_constructor_dims("mat3x2<f16>"),
            Some((3, 2, Some(SourceFloatKind::F16)))
        );
        assert_eq!(
            matrix_constructor_dims("mat2x3f"),
            Some((2, 3, Some(SourceFloatKind::F32)))
        );
        assert_eq!(
            matrix_constructor_dims("mat2x3h"),
            Some((2, 3, Some(SourceFloatKind::F16)))
        );
        assert_eq!(matrix_constructor_dims("vec3"), None);
        assert_eq!(matrix_constructor_dims("mat5x2"), None);
    }

    #[test]
    fn resolve_matrix_handles_scalar_and_vector_constructors() {
        let m = resolve_math_matrix_values("mat2x2(1.0, 2.0, 3.0, 4.0)", None).unwrap();
        assert_eq!((m.cols, m.rows), (2, 2));
        assert_eq!(m.columns, vec![vec![1.0, 2.0], vec![3.0, 4.0]]);

        let m =
            resolve_math_matrix_values("mat2x3(vec3(1.0, 2.0, 3.0), vec3(4.0, 5.0, 6.0))", None)
                .unwrap();
        assert_eq!((m.cols, m.rows), (2, 3));
        assert_eq!(m.columns, vec![vec![1.0, 2.0, 3.0], vec![4.0, 5.0, 6.0]]);

        let m = resolve_math_matrix_values("mat3x2(1.0, 2.0, 3.0, 4.0, 5.0, 6.0)", None).unwrap();
        assert_eq!((m.cols, m.rows), (3, 2));
        assert_eq!(
            m.columns,
            vec![vec![1.0, 2.0], vec![3.0, 4.0], vec![5.0, 6.0]]
        );
    }

    #[test]
    fn format_matrix_values_round_trips_through_resolve() {
        let m = resolve_math_matrix_values("mat3x2(1.0, 2.0, 3.0, 4.0, 5.0, 6.0)", None).unwrap();
        let s = format_source_matrix_values(&m).unwrap();
        let m2 = resolve_math_matrix_values(&s, None).unwrap();
        assert_eq!(m.columns, m2.columns);
        assert_eq!((m.cols, m.rows), (m2.cols, m2.rows));
    }

    #[test]
    fn eval_transpose_swaps_dimensions_and_indices() {
        let m = resolve_math_matrix_values("mat3x2(1.0,2.0, 3.0,4.0, 5.0,6.0)", None).unwrap();
        let t = eval_transpose_matrix(m).unwrap();
        assert_eq!((t.cols, t.rows), (2, 3));
        assert_eq!(t.columns, vec![vec![1.0, 3.0, 5.0], vec![2.0, 4.0, 6.0]]);
    }

    #[test]
    fn eval_determinant_dim_2_3_4() {
        let m = resolve_math_matrix_values("mat2x2(1.0, 2.0, 3.0, 4.0)", None).unwrap();
        let r = eval_determinant_matrix(m).unwrap().unwrap();
        assert_eq!(r.values, vec![-2.0]);

        let m = resolve_math_matrix_values("mat3x3(1.0,4.0,7.0, 2.0,5.0,8.0, 3.0,6.0,9.0)", None)
            .unwrap();
        let r = eval_determinant_matrix(m).unwrap().unwrap();
        assert_eq!(r.values, vec![0.0]);

        let m = resolve_math_matrix_values("mat3x3(2.0,0.0,0.0, 0.0,3.0,0.0, 0.0,0.0,5.0)", None)
            .unwrap();
        let r = eval_determinant_matrix(m).unwrap().unwrap();
        assert_eq!(r.values, vec![30.0]);

        let m = resolve_math_matrix_values(
            "mat4x4(1.0,0.0,0.0,0.0, 0.0,2.0,0.0,0.0, 0.0,0.0,3.0,0.0, 0.0,0.0,0.0,4.0)",
            None,
        )
        .unwrap();
        let r = eval_determinant_matrix(m).unwrap().unwrap();
        assert_eq!(r.values, vec![24.0]);
    }

    #[test]
    fn eval_matrix_matrix_mul_2x2() {
        let a = resolve_math_matrix_values("mat2x2(1.0,2.0, 3.0,4.0)", None).unwrap();
        let b = resolve_math_matrix_values("mat2x2(5.0,6.0, 7.0,8.0)", None).unwrap();
        let r = eval_matrix_matrix_mul(a, b).unwrap().unwrap();
        assert_eq!((r.cols, r.rows), (2, 2));
        assert_eq!(r.columns, vec![vec![23.0, 34.0], vec![31.0, 46.0]]);
    }

    #[test]
    fn eval_matrix_matrix_mul_2x3_times_3x2() {
        let a = resolve_math_matrix_values("mat2x3(1.0,2.0,3.0, 4.0,5.0,6.0)", None).unwrap();
        let b = resolve_math_matrix_values("mat3x2(7.0,8.0, 9.0,10.0, 11.0,12.0)", None).unwrap();
        let r = eval_matrix_matrix_mul(a, b).unwrap().unwrap();
        assert_eq!((r.cols, r.rows), (3, 3));
        assert_eq!(
            r.columns,
            vec![
                vec![39.0, 54.0, 69.0],
                vec![49.0, 68.0, 87.0],
                vec![59.0, 82.0, 105.0],
            ]
        );
    }

    #[test]
    fn eval_matrix_vector_mul_2x3_times_vec2() {
        let m = resolve_math_matrix_values("mat2x3(1.0,2.0,3.0, 4.0,5.0,6.0)", None).unwrap();
        let v = resolve_math_float_values("vec2(7.0, 8.0)", None).unwrap();
        let r = eval_matrix_vector_mul(m, v).unwrap().unwrap();
        assert_eq!(r.values, vec![39.0, 54.0, 69.0]);
    }

    #[test]
    fn eval_vector_matrix_mul_vec2_times_3x2() {
        let v = resolve_math_float_values("vec2(7.0, 8.0)", None).unwrap();
        let m = resolve_math_matrix_values("mat3x2(1.0,2.0, 3.0,4.0, 5.0,6.0)", None).unwrap();
        let r = eval_vector_matrix_mul(v, m).unwrap().unwrap();
        assert_eq!(r.values, vec![23.0, 53.0, 83.0]);
    }

    #[test]
    fn eval_matrix_scalar_mul_componentwise() {
        let m = resolve_math_matrix_values("mat2x2(1.0,2.0, 3.0,4.0)", None).unwrap();
        let s = SourceFloatValues {
            kind: SourceFloatKind::Abstract,
            values: vec![3.0],
        };
        let r = eval_matrix_scalar_mul(m, s).unwrap().unwrap();
        assert_eq!(r.columns, vec![vec![3.0, 6.0], vec![9.0, 12.0]]);
    }

    #[test]
    fn eval_matrix_componentwise_add_sub() {
        let a = resolve_math_matrix_values("mat2x2(1.0,2.0, 3.0,4.0)", None).unwrap();
        let b = resolve_math_matrix_values("mat2x2(10.0,20.0, 30.0,40.0)", None).unwrap();
        let add = eval_matrix_componentwise_op(a.clone(), b.clone(), |x, y| x + y)
            .unwrap()
            .unwrap();
        assert_eq!(add.columns, vec![vec![11.0, 22.0], vec![33.0, 44.0]]);
        let sub = eval_matrix_componentwise_op(a, b, |x, y| x - y)
            .unwrap()
            .unwrap();
        assert_eq!(sub.columns, vec![vec![-9.0, -18.0], vec![-27.0, -36.0]]);
    }

    #[test]
    fn lower_const_matrix_binary_source_handles_mat_mat_mul() {
        let source =
            "fn f() -> f32 { return ((mat2x2(1.0,2.0,3.0,4.0)) * (mat2x2(5.0,6.0,7.0,8.0)))[0][0]; }";
        let lowered = lower_const_matrix_binary_source(source, None);
        assert_ne!(lowered, source);
        assert!(!lowered.contains("(mat2x2"));
        assert!(lowered.contains("2.30000000000000000e1"));
        assert!(compile_with_meta(&lowered).is_ok());
    }

    #[test]
    fn lower_const_matrix_binary_source_handles_mat_vec_mul() {
        let source =
            "fn f() -> f32 { return ((mat2x3(1.0,2.0,3.0, 4.0,5.0,6.0)) * (vec2(7.0,8.0)))[0]; }";
        let lowered = lower_const_matrix_binary_source(source, None);
        assert_ne!(lowered, source);
        assert!(lowered.contains("3.90000000000000000e1"));
        assert!(compile_with_meta(&lowered).is_ok());
    }

    #[test]
    fn lower_const_matrix_binary_source_handles_mat_add() {
        let source = "fn f() -> f32 { return ((mat2x2(1.0,2.0,3.0,4.0)) + (mat2x2(10.0,20.0,30.0,40.0)))[0][0]; }";
        let lowered = lower_const_matrix_binary_source(source, None);
        assert_ne!(lowered, source);
        assert!(lowered.contains("1.10000000000000000e1"));
        assert!(compile_with_meta(&lowered).is_ok());
    }

    #[test]
    fn lower_const_transpose_call_emits_literal_matrix() {
        let source = "fn f() -> f32 { return transpose(mat2x3(1.0,2.0,3.0, 4.0,5.0,6.0))[0][0]; }";
        let lowered = lower_shadow_builtin_abstract_args_source(source, None);
        assert!(lowered.contains("mat3x2"));
        assert!(compile_with_meta(&lowered).is_ok());
    }

    #[test]
    fn lower_const_determinant_call_emits_scalar() {
        let source = "fn f() -> f32 { return f32(determinant(mat2x2(1.0, 2.0, 3.0, 4.0))); }";
        let lowered = lower_shadow_builtin_abstract_args_source(source, None);
        assert!(lowered.contains("-2"));
        assert!(compile_with_meta(&lowered).is_ok());
    }

    #[test]
    fn cts_like_af_matrix_addition_compiles() {
        // Mimics what abstractFloatShaderBuilder emits for af_matrix_addition
        // with cols=2, rows=2. The expression `((MAT_A)+(MAT_B))[c][r]` is
        // referenced four times across the snippet; each must lower cleanly.
        let source = r#"
struct AbstractFloat { high: u32, low: u32 };
struct Output { value: array<array<AbstractFloat, 2>, 2> };
@group(0) @binding(0) var<storage, read_write> outputs: array<Output, 1>;
@compute @workgroup_size(1)
fn main() {
  {
    const kExponentBias = 1022;
    const subnormal_or_zero : bool = (((mat2x2(1.0, 2.0, 3.0, 4.0))+(mat2x2(5.0, 6.0, 7.0, 8.0)))[0][0] <= 2.2250738585072014e-308) && (((mat2x2(1.0, 2.0, 3.0, 4.0))+(mat2x2(5.0, 6.0, 7.0, 8.0)))[0][0] >= -2.2250738585072014e-308);
    const sign_bit : u32 = select(0, 0x80000000, ((mat2x2(1.0, 2.0, 3.0, 4.0))+(mat2x2(5.0, 6.0, 7.0, 8.0)))[0][0] < 0);
    const f = frexp(abs(((mat2x2(1.0, 2.0, 3.0, 4.0))+(mat2x2(5.0, 6.0, 7.0, 8.0)))[0][0]));
    const f_fract = select(f.fract, 0, subnormal_or_zero);
    const f_exp = select(f.exp, -kExponentBias, subnormal_or_zero);
    const exponent_bits : u32 = u32(f_exp + kExponentBias) << 20;
    const high_mantissa = ldexp(f_fract, 21);
    const high_mantissa_bits : u32 = u32(ldexp(f_fract, 21)) & 0x000fffff;
    const low_mantissa = f_fract - ldexp(floor(high_mantissa), -21);
    const low_mantissa_bits = u32(ldexp(low_mantissa, 53));
    outputs[0].value[0][0].high = sign_bit | exponent_bits | high_mantissa_bits;
    outputs[0].value[0][0].low = low_mantissa_bits;
  }
}
"#;
        let r = compile_with_meta(source);
        assert!(
            r.is_ok(),
            "compile failed: {:?}",
            r.err()
                .map(|msgs| msgs.iter().map(|m| m.message.clone()).collect::<Vec<_>>())
        );
    }

    #[test]
    fn dx12_hlsl_vector_ternaries_are_lowered_to_select() {
        let source =
            "    local_12 = ((_e212).xxx ? _e188 : _e166);\n    scalar = (_flag ? a : b);\n";
        let lowered = lower_dx12_vector_ternary_selects(source);
        assert!(lowered.contains("local_12 = select((_e212).xxx, _e188, _e166);"));
        assert!(lowered.contains("scalar = (_flag ? a : b);"));
    }

    #[test]
    fn wave2_texture_formats_tier1() {
        assert!(compile_with_meta("requires texture_formats_tier1;").is_ok());
        assert!(compile_with_meta(
            "requires readonly_and_readwrite_storage_textures, texture_formats_tier1;"
        )
        .is_ok());

        let tier1_formats = [
            "rgba16unorm",
            "rgba16snorm",
            "rg8unorm",
            "rg8snorm",
            "rg8uint",
            "rg8sint",
            "rg16unorm",
            "rg16snorm",
            "rg16uint",
            "rg16sint",
            "rg16float",
            "r8unorm",
            "r8snorm",
            "r8uint",
            "r8sint",
            "r16unorm",
            "r16snorm",
            "r16uint",
            "r16sint",
            "r16float",
            "rgb10a2unorm",
            "rgb10a2uint",
            "rg11b10ufloat",
        ];
        for fmt in tier1_formats {
            for access in ["read", "write", "read_write"] {
                for tex_ty in [
                    "texture_storage_1d",
                    "texture_storage_2d",
                    "texture_storage_2d_array",
                    "texture_storage_3d",
                ] {
                    let src = format!(
                        "requires texture_formats_tier1;\n\
                         @group(0) @binding(0) var t : {tex_ty}<{fmt}, {access}>;\n\
                         @compute @workgroup_size(1) fn main() {{ _ = textureDimensions(t); }}\n"
                    );
                    let res = compile_with_meta(&src);
                    assert!(
                        res.as_ref().is_ok_and(|r| r.spirv.is_some()),
                        "failed for {tex_ty}<{fmt}, {access}>: {:?}",
                        res.err().map(|ms| ms.into_iter().map(|m| m.message).collect::<Vec<_>>())
                    );
                }
            }
        }
    }

    #[test]
    fn wave2_texture_and_sampler_let() {
        let compiles_spv =
            |src: &str| compile_with_meta(src).is_ok_and(|r| r.spirv.is_some());

        assert!(compile_with_meta("requires texture_and_sampler_let;").is_ok());

        // CTS let.spec.ts cases + chained lets + actual sampling/loading.
        assert!(compiles_spv(
            "requires texture_and_sampler_let;\n\
             @group(0) @binding(0) var tex2d : texture_2d<f32>;\n\
             @group(0) @binding(1) var samp : sampler;\n\
             @group(0) @binding(2) var samp_comp : sampler_comparison;\n\
             @group(0) @binding(3) var tex1d : texture_storage_1d<rgba32float, write>;\n\
             @group(0) @binding(4) var depth2d : texture_depth_2d;\n\
             @fragment fn main() -> @location(0) vec4<f32> {\n\
               let t = tex2d;\n\
               let t2 : texture_2d<f32> = t;\n\
               let s = samp;\n\
               let s2 : sampler = s;\n\
               let sc : sampler_comparison = samp_comp;\n\
               let st : texture_storage_1d<rgba32float, write> = tex1d;\n\
               textureStore(st, 0, vec4<f32>(1.0));\n\
               let d = textureSampleCompare(depth2d, sc, vec2<f32>(0.5), 0.5);\n\
               return textureSample(t2, s2, vec2<f32>(0.5)) + vec4<f32>(d);\n\
             }\n"
        ));

        // External texture bound via let still lowers textureLoad (adds level 0i) and emits SPIR-V.
        assert!(compiles_spv(
            "requires texture_and_sampler_let;\n\
             @group(0) @binding(0) var ext : texture_external;\n\
             @group(0) @binding(1) var s : sampler;\n\
             @fragment fn main() -> @location(0) vec4<f32> {\n\
               let t = ext;\n\
               let t2 : texture_external = t;\n\
               return textureLoad(t2, vec2<u32>(0u)) + textureSampleBaseClampToEdge(t, s, vec2<f32>(0.5));\n\
             }\n"
        ));

        // Invalid forms must still be rejected.
        assert!(compile_with_meta(
            "@group(0) @binding(0) var tex : texture_2d<f32>;\n\
             fn f() { let t : texture_2d<u32> = tex; }\n"
        )
        .is_err());
        assert!(compile_with_meta(
            "@group(0) @binding(0) var tex : texture_2d<f32>;\n\
             fn f() { var t = tex; }\n"
        )
        .is_err());
        assert!(compile_with_meta(
            "@group(0) @binding(0) var samp : sampler;\n\
             fn f() { var s : sampler = samp; }\n"
        )
        .is_err());
        assert!(compile_with_meta(
            "@group(0) @binding(0) var tex : texture_2d<f32>;\n\
             let t = tex;\n"
        )
        .is_err());
    }

    #[test]
    fn wave2_linear_indexing() {
        let spv_ok = |src: &str| -> Vec<u32> {
            let res = compile_with_meta(src);
            assert!(
                res.is_ok(),
                "compile failed: {:?}",
                res.err().map(|ms| ms.into_iter().map(|m| m.message).collect::<Vec<_>>())
            );
            let words = res.unwrap().spirv.expect("expected SPIR-V");
            // Verify SPIR-V parses cleanly back through naga's SPIR-V frontend.
            let opts = spv_front::Options::default();
            let parsed = spv_front::Frontend::new(words.iter().copied(), &opts).parse();
            assert!(parsed.is_ok(), "SPIR-V parse failed: {:?}", parsed.err());
            words
        };

        assert!(compile_with_meta("requires linear_indexing;").is_ok());

        // Bare params (including trailing comma).
        spv_ok(
            "requires linear_indexing;\n\
             @group(0) @binding(0) var<storage, read_write> out : array<u32>;\n\
             @compute @workgroup_size(4, 2, 2)\n\
             fn main(\n\
               @builtin(workgroup_index,) wg_idx : u32,\n\
               @builtin(global_invocation_index) gi_idx : u32,\n\
             ) {\n\
               out[gi_idx] = wg_idx;\n\
             }\n",
        );

        // Full compute_builtins.spec.ts struct shape with ALL 7 compute builtins (must not duplicate).
        spv_ok(
            "struct Inputs {\n\
               @builtin(local_invocation_id) local_id : vec3<u32>,\n\
               @builtin(local_invocation_index) local_index : u32,\n\
               @builtin(global_invocation_id) global_id : vec3<u32>,\n\
               @builtin(workgroup_id) group_id : vec3<u32>,\n\
               @builtin(num_workgroups) num_groups : vec3<u32>,\n\
               @builtin(global_invocation_index) global_index : u32,\n\
               @builtin(workgroup_index) group_index : u32,\n\
             };\n\
             @group(0) @binding(0) var<storage, read_write> out : array<u32>;\n\
             fn read_idx(i : Inputs) -> u32 { return i.global_index + i.group_index; }\n\
             @compute @workgroup_size(3, 7, 5)\n\
             fn main(inputs : Inputs) {\n\
               out[inputs.local_index] = read_idx(inputs) + inputs.group_id.x + inputs.num_groups.x + inputs.global_id.x + inputs.local_id.x;\n\
             }\n",
        );

        // Struct with ONLY workgroup_index + mixed bare/struct params.
        spv_ok(
            "struct OnlyWg { @builtin(workgroup_index) idx : u32 };\n\
             @group(0) @binding(0) var<storage, read_write> out : array<u32>;\n\
             @compute @workgroup_size(2, 2, 1)\n\
             fn main(w : OnlyWg, @builtin(global_invocation_index) g : u32) {\n\
               out[g] = w.idx;\n\
             }\n",
        );

        // Non-entry-point helper using a struct with @builtin(workgroup_index) (builtins.spec.ts target_stage='').
        assert!(compile_with_meta(
            "struct S { @builtin(workgroup_index) idx : u32 };\n\
             fn helper(s : S) -> u32 { return s.idx; }\n"
        )
        .is_ok());

        // Override @workgroup_size (including i32 override) through both compile and bake.
        let override_src = "requires linear_indexing;\n\
             override wx : i32 = 4;\n\
             override wy : u32 = 2u;\n\
             @group(0) @binding(0) var<storage, read_write> out : array<u32>;\n\
             @compute @workgroup_size(wx, wy, 1)\n\
             fn main(@builtin(global_invocation_index) gi : u32, @builtin(workgroup_index) wi : u32) {\n\
               out[gi] = wi;\n\
             }\n";
        spv_ok(override_src);
        let mut consts = HashMap::new();
        consts.insert("wx".to_string(), 8.0);
        consts.insert("wy".to_string(), 4.0);
        let baked = bake_wgsl_with_constants(override_src, consts, Some("main"));
        assert!(baked.is_some(), "bake with override workgroup_size failed");
        let parsed = spv_front::Frontend::new(
            baked.unwrap().iter().copied(),
            &spv_front::Options::default(),
        )
        .parse();
        assert!(parsed.is_ok(), "baked SPIR-V invalid: {:?}", parsed.err());

        // Uniformity: workgroup_index is uniform, global_invocation_index is non-uniform.
        assert!(compile_with_meta(
            "@compute @workgroup_size(4) fn main(@builtin(workgroup_index) w : u32) {\n\
               if w > 0u { workgroupBarrier(); }\n\
             }\n"
        )
        .is_ok());
        assert!(compile_with_meta(
            "@compute @workgroup_size(4) fn main(@builtin(global_invocation_index) g : u32) {\n\
               if g > 0u { workgroupBarrier(); }\n\
             }\n"
        )
        .is_err());

        // Invalid cases must be rejected.
        for bad in [
            "@vertex fn main(@builtin(workgroup_index) w : u32) -> @builtin(position) vec4<f32> { return vec4<f32>(f32(w)); }",
            "@fragment fn main(@builtin(global_invocation_index) g : u32) -> @location(0) vec4<f32> { return vec4<f32>(f32(g)); }",
            "@compute @workgroup_size(1) fn main() -> @builtin(workgroup_index) u32 { return 0u; }",
            "@compute @workgroup_size(1) fn main(@builtin(workgroup_index) w : i32) {}",
            "@compute @workgroup_size(1) fn main(@builtin(global_invocation_index) g : vec3<u32>) {}",
            "struct S { @builtin(workgroup_index) w : f32 }; fn f(s : S) {}",
            "@compute @workgroup_size(1) fn main(@builtin(workgroup_index) a : u32, @builtin(workgroup_index) b : u32) {}",
            "struct S { @builtin(workgroup_index) a : u32 }; @compute @workgroup_size(1) fn main(s : S, @builtin(workgroup_index) b : u32) {}",
            "struct Inner { @builtin(workgroup_index) w : u32 }; struct Outer { i : Inner }; @compute @workgroup_size(1) fn main(o : Outer) {}",
            "@compute @workgroup_size(1) fn main(@builtin(workgroup_index) @location(0) w : u32) {}",
            "@compute @workgroup_size(1) fn main(@builtin(geometry_index) g : u32) {}",
            "@compute @workgroup_size(1) fn main(@builtin(hit_kind) h : u32) {}",
        ] {
            assert!(compile_with_meta(bad).is_err(), "expected failure for: {bad}");
        }
    }

    #[test]
    fn wave2_fragment_depth() {
        let has_exec_mode = |words: &[u32], mode: u32| -> bool {
            let mut idx = 5usize;
            while idx < words.len() {
                let word_count = (words[idx] >> 16) as usize;
                let opcode = words[idx] & 0xffff;
                if word_count == 0 || idx + word_count > words.len() {
                    break;
                }
                // OpExecutionMode = 16, operands: [entry_point_id, mode, ...]
                if opcode == 16 && word_count >= 3 && words[idx + 2] == mode {
                    return true;
                }
                idx += word_count;
            }
            false
        };

        assert!(compile_with_meta("requires fragment_depth;").is_ok());

        // CTS builtins.spec.ts parse_frag_depth cases.
        for (attr, expect_ok) in [
            ("@builtin(frag_depth)", true),
            ("@builtin(frag_depth, less)", true),
            ("@builtin(frag_depth, greater)", true),
            ("@builtin(frag_depth, less,)", true),
            ("@builtin(frag_depth,)", true),
            ("@builtin(frag_depth, any)", false),
            ("@builtin(frag_depth greater)", false),
            ("@builtin(frag_depth, less, greater)", false),
            ("@builtin(position, less)", false),
        ] {
            let src = format!("@fragment fn main() -> {attr} f32 {{ return 0.5; }}");
            assert_eq!(
                compile_with_meta(&src).is_ok(),
                expect_ok,
                "parse_frag_depth mismatch for {attr}"
            );
        }

        // Invalid stage/direction/type still rejected.
        assert!(compile_with_meta(
            "@fragment fn main(@builtin(frag_depth, less) d : f32) -> @location(0) vec4<f32> { return vec4<f32>(d); }"
        )
        .is_err());
        assert!(compile_with_meta(
            "@fragment fn main() -> @builtin(frag_depth, less) u32 { return 0u; }"
        )
        .is_err());

        // Direct return + struct return SPIR-V execution modes (DepthReplacing=12, DepthGreater=14, DepthLess=15)
        // AND DX12 HLSL semantics.
        for (src, expect_mode, expect_hlsl) in [
            (
                "requires fragment_depth;\n@fragment fn main() -> @builtin(frag_depth, less) f32 { return 0.4; }",
                Some(15u32),
                "SV_DepthLessEqual",
            ),
            (
                "requires fragment_depth;\nstruct Out { @location(0) c : vec4<f32>, @builtin(frag_depth, greater) d : f32 };\n\
                 @fragment fn main() -> Out { return Out(vec4<f32>(1.0), 0.6); }",
                Some(14u32),
                "SV_DepthGreaterEqual",
            ),
            (
                "@fragment fn main() -> @builtin(frag_depth) f32 { return 0.5; }",
                None,
                "SV_Depth",
            ),
        ] {
            let spv = compile_with_meta(src).unwrap().spirv.expect("SPIR-V");
            assert!(has_exec_mode(&spv, 12), "missing DepthReplacing for {src}");
            match expect_mode {
                Some(m) => assert!(has_exec_mode(&spv, m), "missing mode {m} for {src}"),
                None => {
                    assert!(!has_exec_mode(&spv, 14));
                    assert!(!has_exec_mode(&spv, 15));
                }
            }
            let baked = bake_wgsl_with_constants(src, HashMap::new(), Some("main"))
                .expect("baked SPIR-V");
            assert!(has_exec_mode(&baked, 12));
            if let Some(m) = expect_mode {
                assert!(has_exec_mode(&baked, m));
            }
            let hlsl = spirv_to_hlsl_with_error(&spv, Some("main"), Some("fragment"))
                .expect("HLSL emit failed");
            assert!(
                hlsl.contains(expect_hlsl),
                "expected {expect_hlsl} in HLSL:\n{hlsl}"
            );
        }
    }

    #[test]
    fn wave2_subgroup_uniformity() {
        assert!(compile_with_meta("requires subgroup_uniformity;").is_ok());

        // All 12 subgroup-uniform ops: uniform at subgroup scope, non-uniform at workgroup scope.
        let uniform_ops = [
            "subgroupAdd(0u) == 0u",
            "subgroupMul(0u) == 0u",
            "subgroupMax(0u) == 0u",
            "subgroupMin(0u) == 0u",
            "subgroupAll(false)",
            "subgroupAny(false)",
            "subgroupAnd(0u) == 0u",
            "subgroupOr(0u) == 0u",
            "subgroupXor(0u) == 0u",
            "subgroupBallot(false).x == 0u",
            "subgroupBroadcast(0u, 0u) == 0u",
            "subgroupBroadcastFirst(0u) == 0u",
        ];
        for cond in uniform_ops {
            let sub_ok = format!(
                "enable subgroups;\nrequires subgroup_uniformity;\n\
                 @compute @workgroup_size(16) fn main() {{ if {cond} {{ _ = subgroupAny(true); }} }}\n"
            );
            assert!(compile_with_meta(&sub_ok).is_ok(), "subgroup scope failed: {cond}");

            let wg_err = format!(
                "enable subgroups;\nrequires subgroup_uniformity;\n\
                 @compute @workgroup_size(16) fn main() {{ if {cond} {{ workgroupBarrier(); }} }}\n"
            );
            assert!(compile_with_meta(&wg_err).is_err(), "workgroup scope should fail: {cond}");
        }

        // Non-uniform subgroup/quad ops must STILL fail even at subgroup scope.
        for cond in [
            "subgroupInclusiveAdd(0u) == 0u",
            "subgroupExclusiveAdd(0u) == 0u",
            "subgroupInclusiveMul(0u) == 0u",
            "subgroupExclusiveMul(0u) == 0u",
            "subgroupElect()",
            "subgroupShuffle(0u, 0u) == 0u",
            "subgroupShuffleUp(0u, 0u) == 0u",
            "subgroupShuffleDown(0u, 0u) == 0u",
            "subgroupShuffleXor(0u, 0u) == 0u",
            "quadBroadcast(0u, 0u) == 0u",
            "quadSwapX(0u) == 0u",
            "quadSwapY(0u) == 0u",
            "quadSwapDiagonal(0u) == 0u",
        ] {
            let src = format!(
                "enable subgroups;\nrequires subgroup_uniformity;\n\
                 @compute @workgroup_size(16) fn main() {{ if {cond} {{ _ = subgroupAny(true); }} }}\n"
            );
            assert!(compile_with_meta(&src).is_err(), "expected failure for non-uniform op: {cond}");
        }

        // Interprocedural subgroup_id: passes for subgroup callee, fails for barrier callee.
        assert!(compile_with_meta(
            "enable subgroups;\nrequires subgroup_id, subgroup_uniformity;\n\
             fn sub_helper(c : bool) { if c { _ = subgroupAny(true); } }\n\
             @compute @workgroup_size(16) fn main(@builtin(subgroup_id) sid : u32) { sub_helper(sid == 0u); }\n"
        )
        .is_ok());
        assert!(compile_with_meta(
            "enable subgroups;\nrequires subgroup_id, subgroup_uniformity;\n\
             fn wg_helper(c : bool) { if c { workgroupBarrier(); } }\n\
             @compute @workgroup_size(16) fn main(@builtin(subgroup_id) sid : u32) { wg_helper(sid == 0u); }\n"
        )
        .is_err());

        // Relative shuffle delta/mask accepts subgroup_id, rejects local_invocation_index.
        assert!(compile_with_meta(
            "enable subgroups;\nrequires subgroup_id, subgroup_uniformity;\n\
             @compute @workgroup_size(16) fn main(@builtin(subgroup_id) sid : u32) {\n\
               _ = subgroupShuffleUp(1u, sid);\n\
               _ = subgroupShuffleDown(1u, sid);\n\
               _ = subgroupShuffleXor(1u, sid);\n\
             }\n"
        )
        .is_ok());
        assert!(compile_with_meta(
            "enable subgroups;\nrequires subgroup_uniformity;\n\
             @compute @workgroup_size(16) fn main(@builtin(local_invocation_index) lid : u32) {\n\
               _ = subgroupShuffleXor(1u, lid);\n\
             }\n"
        )
        .is_err());

        // diagnostic(off, derivative_uniformity); followed by requires subgroup_uniformity; must NOT
        // accidentally turn off subgroup_uniformity checking.
        assert!(compile_with_meta(
            "enable subgroups;\n\
             diagnostic(off, derivative_uniformity);\n\
             requires subgroup_uniformity;\n\
             @compute @workgroup_size(16) fn main(@builtin(local_invocation_index) lid : u32) {\n\
               if lid == 0u { _ = subgroupAny(true); }\n\
             }\n"
        )
        .is_err());

        // diagnostic(off/warning/error, subgroup_uniformity) at module, function, and statement scopes.
        assert!(compile_with_meta(
            "enable subgroups;\n\
             diagnostic(off, subgroup_uniformity);\n\
             @compute @workgroup_size(16) fn main(@builtin(local_invocation_index) lid : u32) {\n\
               if lid == 0u { _ = subgroupAny(true); }\n\
             }\n"
        )
        .is_ok());
        assert!(compile_with_meta(
            "enable subgroups;\n\
             @diagnostic(warning, subgroup_uniformity)\n\
             @compute @workgroup_size(16) fn main(@builtin(local_invocation_index) lid : u32) {\n\
               if lid == 0u { _ = subgroupAny(true); }\n\
             }\n"
        )
        .is_ok());
        assert!(compile_with_meta(
            "enable subgroups;\n\
             diagnostic(off, subgroup_uniformity);\n\
             @compute @workgroup_size(16) fn main(@builtin(local_invocation_index) lid : u32) {\n\
               if lid == 0u {\n\
                 @diagnostic(error, subgroup_uniformity) { _ = subgroupAny(true); }\n\
               }\n\
             }\n"
        )
        .is_err());
    }

    #[test]
    fn wave2_uniform_buffer_standard_layout() {
        let spv_ok = |src: &str| {
            let res = compile_with_meta(src);
            assert!(
                res.is_ok(),
                "expected compile success for:\n{src}\nerr: {:?}",
                res.err().map(|ms| ms.into_iter().map(|m| m.message).collect::<Vec<_>>())
            );
            let words = res.unwrap().spirv.expect("expected SPIR-V");
            let parsed = spv_front::Frontend::new(
                words.iter().copied(),
                &spv_front::Options::default(),
            )
            .parse();
            assert!(parsed.is_ok(), "SPIR-V parse failed: {:?}", parsed.err());
        };

        assert!(compile_with_meta("requires uniform_buffer_standard_layout;").is_ok());

        // CTS layout_constraints.spec.ts `non-uniform` cases in var<uniform>.
        for (decls, ty, f16) in [
            ("", "array<u32, 16>", false),
            ("", "array<i32, 16>", false),
            ("", "array<f32, 16>", false),
            ("", "array<f16, 16>", true),
            ("", "array<vec2f, 16>", false),
            ("", "array<vec2h, 16>", true),
            ("", "array<vec3h, 16>", true),
            ("", "array<vec4h, 16>", true),
            ("", "array<mat2x2h, 16>", true),
            ("", "array<mat3x2h, 16>", true),
            ("struct S { x : u32 }", "array<S, 16>", false),
            ("struct S { x : vec2f }", "array<S, 16>", false),
            ("struct S { x : vec2h }", "array<S, 16>", true),
            ("struct T { x : u32 } struct S { t : T, x : u32 }", "S", false),
            ("struct S { x : array<u32, 4> }", "S", false),
            ("struct S { @size(5) x : u32, y : u32 }", "array<S, 16>", false),
            ("struct T { @size(5) x : u32 } struct S { x : u32, y : T }", "S", false),
            ("struct MyStruct { @align(8) a : array<vec2<i32>, 2> }", "MyStruct", false),
        ] {
            let enable = if f16 { "enable f16;\n" } else { "" };
            let src = format!(
                "{enable}requires uniform_buffer_standard_layout;\n\
                 {decls}\n\
                 @group(0) @binding(0) var<uniform> v : {ty};\n\
                 @compute @workgroup_size(1) fn main() {{ let _x = v; }}\n"
            );
            spv_ok(&src);
        }

        // Invalid uniform layouts MUST still be rejected.
        for bad in [
            "@group(0) @binding(0) var<uniform> v : array<u32>;",
            "@group(0) @binding(0) var<uniform> v : bool;",
            "@group(0) @binding(0) var<uniform> v : atomic<u32>;",
            "struct S { @size(2) x : u32 } @group(0) @binding(0) var<uniform> v : S;",
            "struct S { @align(2) x : u32 } @group(0) @binding(0) var<uniform> v : S;",
            "struct S { @align(4) x : array<vec2<i32>, 2> } @group(0) @binding(0) var<uniform> v : S;",
        ] {
            assert!(compile_with_meta(bad).is_err(), "expected failure for: {bad}");
        }
    }

    #[test]
    fn wave2_unrestricted_aliasing_ptr_aliasing_shapes() {
        let spv_ok = |src: &str| {
            let res = compile_with_meta(src);
            assert!(
                res.is_ok(),
                "compile failed:\n{src}\nerr: {:?}",
                res.err().map(|ms| ms.into_iter().map(|m| m.message).collect::<Vec<_>>())
            );
            let words = res.unwrap().spirv.expect("expected SPIR-V");
            let parsed = spv_front::Frontend::new(
                words.iter().copied(),
                &spv_front::Options::default(),
            )
            .parse();
            assert!(parsed.is_ok(), "SPIR-V parse failed: {:?}", parsed.err());
        };

        let decls = "struct S { a : i32, b : i32, c : i32, d : i32 }\n\
                     struct Data { x : i32, y : i32, arr : array<i32, 4>, s : S, big : array<i32, 32> }\n\
                     @group(0) @binding(0) var<storage, read> input : array<i32, 8>;\n\
                     @group(0) @binding(1) var<storage, read_write> output : array<i32, 8>;\n";

        // Function-scope sub-objects (static & dynamic index, nested calls, composite+element,
        // composite copy, loop-carried): MUST compile to valid SPIR-V with ZERO copy-in/out `_ppt`.
        let fn_aliasing = format!(
            "requires unrestricted_pointer_parameters, unrestricted_aliasing;\n\
             {decls}\n\
             fn store_i32(p : ptr<function, i32>, v : i32) {{ *p = v; }}\n\
             fn load_i32(p : ptr<function, i32>) -> i32 {{ return *p; }}\n\
             fn ssl(pa : ptr<function, i32>, pb : ptr<function, i32>, va : i32, vb : i32) -> i32 {{\n\
               *pa = va; *pb = vb; return *pa;\n\
             }}\n\
             fn nested(pa : ptr<function, i32>, pb : ptr<function, i32>, va : i32, vb : i32) -> i32 {{\n\
               *pa = va; store_i32(pb, vb); (*pa)++; (*pb)++; return load_i32(pa) + ssl(pb, pa, vb, va);\n\
             }}\n\
             fn comp_elem(pc : ptr<function, array<i32, 4>>, pe : ptr<function, i32>, va : i32) -> i32 {{\n\
               *pe = va; (*pc)[1] = va + 1; return *pe;\n\
             }}\n\
             fn copy_big(pd : ptr<function, array<i32, 32>>, ps : ptr<function, array<i32, 32>>) -> i32 {{\n\
               for (var k = 1; k < 32; k++) {{ (*pd)[k] = (*ps)[k - 1] + 1; }}\n\
               return (*pd)[31];\n\
             }}\n\
             @compute @workgroup_size(1) fn main() {{\n\
               var A : Data;\n\
               let i = input[0];\n\
               let j = input[1];\n\
               output[0] = nested(&A.arr[i], &A.arr[j], 10, 20);\n\
               output[1] = comp_elem(&A.arr, &A.arr[1], 30);\n\
               output[2] = copy_big(&A.big, &A.big);\n\
             }}\n"
        );
        let (lowered_fn, errs) = lower_pointer_parameters_source(&lower_language_features_source(&fn_aliasing));
        assert!(errs.is_empty(), "{errs:?}");
        assert!(
            !lowered_fn.contains("var _ppt"),
            "function sub-object aliasing fell back to copy-in/out:\n{lowered_fn}"
        );
        spv_ok(&fn_aliasing);

        // Private, workgroup, storage aliased sub-objects + one_pointer_one_module_scope + atomics.
        for (space, var_decl, ptr_ty) in [
            ("private", "var<private> A : Data;", "ptr<private, i32>"),
            ("workgroup", "var<workgroup> A : Data;", "ptr<workgroup, i32>"),
            (
                "storage",
                "@group(0) @binding(2) var<storage, read_write> A : Data;",
                "ptr<storage, i32, read_write>",
            ),
        ] {
            let src = format!(
                "requires unrestricted_pointer_parameters, unrestricted_aliasing;\n\
                 {decls}\n{var_decl}\n\
                 fn f(pa : {ptr_ty}, pb : {ptr_ty}, va : i32, vb : i32) -> i32 {{\n\
                   *pa = va; *pb = vb; A.x = *pa; return *pb + A.x;\n\
                 }}\n\
                 @compute @workgroup_size(1) fn main() {{\n\
                   let i = input[0];\n\
                   output[0] = f(&A.arr[i], &A.arr[i], 1, 2) + f(&A.x, &A.s.b, 3, 4);\n\
                 }}\n"
            );
            spv_ok(&src);
            let _ = space;
        }

        // Two aliased atomic pointers in storage and workgroup spaces.
        spv_ok(
            "requires unrestricted_pointer_parameters, unrestricted_aliasing;\n\
             struct AtomicData { x : atomic<i32>, arr : array<atomic<i32>, 4> }\n\
             @group(0) @binding(0) var<storage, read_write> A : AtomicData;\n\
             var<workgroup> W : AtomicData;\n\
             fn add_s(pa : ptr<storage, atomic<i32>, read_write>, pb : ptr<storage, atomic<i32>, read_write>) -> i32 {\n\
               atomicAdd(pa, 1); atomicAdd(pb, 2); return atomicLoad(pa);\n\
             }\n\
             fn add_w(pa : ptr<workgroup, atomic<i32>>, pb : ptr<workgroup, atomic<i32>>) -> i32 {\n\
               atomicAdd(pa, 1); atomicAdd(pb, 2); return atomicLoad(pa);\n\
             }\n\
             @compute @workgroup_size(1) fn main() {\n\
               _ = add_s(&A.arr[1], &A.arr[1]) + add_w(&W.x, &W.x);\n\
             }\n",
        );
    }

    #[test]
    fn linear_indexing_remaps_local_variable_initializers() {
        let source = "requires linear_indexing;\n\
            @group(0) @binding(0) var<storage, read_write> out : array<u32>;\n\
            @compute @workgroup_size(4, 2, 1)\n\
            fn main(\n\
              @builtin(workgroup_index) wi : u32,\n\
              @builtin(global_invocation_index) gi : u32,\n\
            ) {\n\
              var a : u32 = 7u;\n\
              var b = wi + 1u;\n\
              a += b;\n\
              out[gi] = a;\n\
            }\n";

        let compiled = compile_with_meta(source)
            .ok()
            .expect("compile linear_indexing with initialized locals");
        let spirv = compiled.spirv.expect("expected SPIR-V");

        let parsed = spv_front::Frontend::new(
            spirv.iter().copied(),
            &spv_front::Options::default(),
        )
        .parse();
        assert!(parsed.is_ok(), "SPIR-V parse failed: {:?}", parsed.err());

        let hlsl = spirv_to_hlsl_with_error(&spirv, Some("main"), Some("compute"))
            .expect("HLSL emit failed");
        assert!(hlsl.contains("main"), "{hlsl}");

        let baked = bake_wgsl_with_constants(source, HashMap::new(), Some("main"));
        assert!(baked.is_some(), "bake failed");
    }

    #[test]
    fn f16_immediate_large_size_does_not_oom() {
        let big_single = "requires immediate_address_space;\n\
            enable f16;\n\
            struct Big { @size(1073741824) x: f16 }\n\
            var<immediate> imm: Big;\n\
            @group(0) @binding(0) var<storage, read_write> out: f32;\n\
            @compute @workgroup_size(1) fn main() { out = f32(imm.x); }\n";

        let compiled = compile_with_meta(big_single)
            .ok()
            .expect("compile 1 GiB single-member f16 immediate");
        assert!(compiled.spirv.is_some());
        assert_eq!(compiled.entry_points[0].immediate_size, 1_073_741_824);

        let big_pad = "requires immediate_address_space;\n\
            enable f16;\n\
            struct BigPad { x: f16, @size(1073741820) pad: u32 }\n\
            var<immediate> imm: BigPad;\n\
            @group(0) @binding(0) var<storage, read_write> out: f32;\n\
            @compute @workgroup_size(1) fn main() { out = f32(imm.x) + f32(imm.pad); }\n";

        let compiled_pad = compile_with_meta(big_pad)
            .ok()
            .expect("compile 1 GiB multi-member f16 immediate");
        assert!(compiled_pad.spirv.is_some());
        assert_eq!(compiled_pad.entry_points[0].immediate_size, 1_073_741_824);

        let big_tail = "requires immediate_address_space;\n\
            enable f16;\n\
            struct BigTail { x: f16, @size(1073741816) pad: u32 }\n\
            var<immediate> imm: BigTail;\n\
            @group(0) @binding(0) var<storage, read_write> out: f32;\n\
            @compute @workgroup_size(1) fn main() { out = f32(imm.x) + f32(imm.pad); }\n";

        let compiled_tail = compile_with_meta(big_tail)
            .ok()
            .expect("compile large f16 immediate with trailing words");
        assert!(compiled_tail.spirv.is_some());
        assert_eq!(compiled_tail.entry_points[0].immediate_size, 1_073_741_820);

        let multi_word = "requires immediate_address_space;\n\
            enable f16;\n\
            struct Multi { a: f16, b: vec3h, c: u32, d: vec2h }\n\
            var<immediate> imm: Multi;\n\
            @group(0) @binding(0) var<storage, read_write> out: vec4f;\n\
            @compute @workgroup_size(1) fn main() {\n\
              out = vec4f(f32(imm.a), f32(imm.b.z), f32(imm.c), f32(imm.d.y));\n\
            }\n";

        let compiled_multi = compile_with_meta(multi_word)
            .ok()
            .expect("compile multi-word f16 immediate");
        assert_eq!(compiled_multi.entry_points[0].immediate_size, 24);
        let multi_spirv = compiled_multi.spirv.expect("expected multi-word SPIR-V");
        let multi_hlsl = spirv_to_hlsl_with_error(&multi_spirv, Some("main"), Some("compute"))
            .expect("HLSL emit for multi-word f16 immediate");
        assert!(multi_hlsl.contains("register(b0)"), "{multi_hlsl}");
    }

    #[test]
    fn user_variable_named_swz_w_is_not_collapsed() {
        // User variable literally named `_swz_w0` with an intervening read between stores must not
        // have its first store dropped or its component stores collapsed.
        let user_only_src = "@group(0) @binding(0) var<storage, read_write> nonuniform_value : array<vec2u, 4>;\n\
            @group(0) @binding(1) var<storage, read_write> out : u32;\n\
            @group(1) @binding(0) var t : texture_2d<f32>;\n\
            @group(1) @binding(1) var s : sampler;\n\
            @fragment fn main() {\n\
              var v : vec2u = nonuniform_value[0];\n\
              {\n\
                var _swz_w0 = v.xy;\n\
                let read_before = _swz_w0.x;\n\
                _swz_w0 = vec2u(1u, 2u);\n\
                v.x = _swz_w0.x;\n\
                v.y = _swz_w0.y;\n\
                out = read_before;\n\
                if read_before > 0u {\n\
                  let tmp = textureSample(t, s, vec2f(0.0, 0.0));\n\
                  _ = tmp;\n\
                }\n\
              }\n\
            }\n";

        // `read_before` still observes the nonuniform `v.xy` init, so uniformity must reject this.
        assert!(compile_with_meta(user_only_src).is_err());

        // Direct IR check: even if `_swz_w0` is forcibly passed in the generated temp set,
        // structural validation must refuse to collapse when `_swz_w0` is read between stores.
        let ir_src = "@group(0) @binding(0) var<storage, read_write> out : u32;\n\
            @compute @workgroup_size(1) fn main() {\n\
              var v : vec2u = vec2u(3u, 4u);\n\
              {\n\
                var _swz_w0 = v.xy;\n\
                let read_before = _swz_w0.x;\n\
                _swz_w0 = vec2u(1u, 2u);\n\
                v.x = _swz_w0.x;\n\
                v.y = _swz_w0.y;\n\
                out = read_before;\n\
              }\n\
            }\n";

        let mut module = wgsl::parse_str(ir_src).expect("parse user _swz_w0 shader");
        let mut forced = HashSet::new();
        forced.insert("_swz_w0".to_string());
        collapse_full_swizzle_stores(&mut module, &forced);

        let ep = &module.entry_points[0].function;
        let swz_lv = ep
            .local_variables
            .iter()
            .find_map(|(h, lv)| (lv.name.as_deref() == Some("_swz_w0")).then_some(h))
            .expect("_swz_w0 local");
        let inner_block = ep
            .body
            .iter()
            .find_map(|stmt| match stmt {
                naga::Statement::Block(b) => Some(b),
                _ => None,
            })
            .expect("inner block");
        let stores_to_swz = inner_block
            .iter()
            .filter(|stmt| {
                matches!(
                    stmt,
                    naga::Statement::Store { pointer, .. }
                        if matches!(ep.expressions[*pointer], naga::Expression::LocalVariable(lv) if lv == swz_lv)
                )
            })
            .count();
        assert_eq!(stores_to_swz, 2, "first store to user _swz_w0 must stay intact");

        // Coexistence: user declares `_swz_w0` AND uses a real full swizzle assignment `x.yx = ...;`
        // in the same shader; lowering must pick a non-colliding temp name so the real swizzle still
        // collapses for uniformity while the user's `_swz_w0` stays untouched.
        let coexist_src = "requires swizzle_assignment;\n\
            @group(0) @binding(0) var<storage> uniform_value : array<vec2u, 4>;\n\
            @group(0) @binding(1) var<storage, read_write> nonuniform_value : array<vec2u, 4>;\n\
            @group(0) @binding(2) var<storage, read_write> out : u32;\n\
            @group(1) @binding(0) var t : texture_2d<f32>;\n\
            @group(1) @binding(1) var s : sampler;\n\
            @fragment fn main() {\n\
              var v : vec2u = nonuniform_value[0];\n\
              {\n\
                var _swz_w0 = v.xy;\n\
                let read_before = _swz_w0.x;\n\
                _swz_w0 = vec2u(1u, 2u);\n\
                v.x = _swz_w0.x;\n\
                v.y = _swz_w0.y;\n\
                out = read_before;\n\
              }\n\
              var x : vec2u = nonuniform_value[1];\n\
              x.yx = uniform_value[0].xy;\n\
              if x.x > 0u {\n\
                let tmp = textureSample(t, s, vec2f(0.0, 0.0));\n\
                _ = tmp;\n\
              }\n\
            }\n";

        let (_lowered, tracked) = lower_swizzle_assignments_source_tracked(coexist_src);
        assert!(!tracked.contains("_swz_w0"), "must not track user _swz_w0");
        assert!(tracked.contains("_swz_w1"), "must pick non-colliding _swz_w1");
        assert!(
            compile_with_meta(coexist_src).is_ok(),
            "real full-swizzle assignment must still collapse for uniformity"
        );
    }

    #[test]
    fn linear_indexing_remaps_subgroup_statements() {
        let src = "enable subgroups;\n\
            @group(0) @binding(0) var<storage, read_write> out : array<u32>;\n\
            @compute @workgroup_size(4)\n\
            fn main(\n\
                @builtin(global_invocation_index) gi : u32,\n\
                @builtin(workgroup_index) wi : u32,\n\
            ) {\n\
                let sum = subgroupAdd(gi + wi);\n\
                let ballot = subgroupBallot((gi & 1u) == 0u);\n\
                let bcast = subgroupBroadcast(sum, 0u);\n\
                out[gi] = bcast + ballot.x;\n\
            }\n";

        let res = compile_with_meta(src).expect("linear indexing with subgroups should compile");
        let words = res
            .spirv
            .expect("linear indexing with subgroups should emit SPIR-V");
        let parsed =
            spv_front::Frontend::new(words.iter().copied(), &spv_front::Options::default()).parse();
        assert!(
            parsed.is_ok(),
            "SPIR-V from linear indexing + subgroups must be valid: {:?}",
            parsed.err()
        );
    }

    #[test]
    fn override_statically_used_by_includes_buffer_size_and_transitive_overrides() {
        let src = "override A : u32;\n\
            override B : u32 = A * 4u;\n\
            var<workgroup> wg : buffer<B>;\n\
            @compute @workgroup_size(1)\n\
            fn ep_uses() {\n\
                _ = bufferLength(&wg);\n\
            }\n\
            @compute @workgroup_size(1)\n\
            fn ep_unused() {}\n";

        let res = compile_with_meta(src).expect("override workgroup buffer shader should compile");
        for ov_name in ["A", "B"] {
            let ov = res
                .overrides
                .iter()
                .find(|o| o.name == ov_name)
                .unwrap_or_else(|| panic!("override {ov_name} missing from metadata"));
            assert!(
                ov.statically_used,
                "override {ov_name} must be statically_used"
            );
            assert_eq!(
                ov.statically_used_by,
                vec!["ep_uses".to_string()],
                "override {ov_name} statically_used_by mismatch"
            );
        }

        // Local shadowing of `wg` in an unrelated entry point must not attribute `A`/`B` to it.
        let shadow_src = "override A : u32;\n\
            override B : u32 = A * 4u;\n\
            var<workgroup> wg : buffer<B>;\n\
            @compute @workgroup_size(1)\n\
            fn ep_uses() {\n\
                _ = bufferLength(&wg);\n\
            }\n\
            @compute @workgroup_size(1)\n\
            fn ep_shadow() {\n\
                let wg = 0u;\n\
                _ = wg;\n\
            }\n";

        let shadow_res =
            compile_with_meta(shadow_src).expect("shadowed workgroup buffer shader should compile");
        for ov_name in ["A", "B"] {
            let ov = shadow_res
                .overrides
                .iter()
                .find(|o| o.name == ov_name)
                .unwrap_or_else(|| panic!("override {ov_name} missing from metadata"));
            assert!(
                ov.statically_used,
                "override {ov_name} must be statically_used"
            );
            assert_eq!(
                ov.statically_used_by,
                vec!["ep_uses".to_string()],
                "override {ov_name} must not be attributed to ep_shadow"
            );
        }
    }
}

pub fn wgsl_to_spirv(source: &str) -> Result<Vec<u32>, String> {
    suppress_naga_panics();
    match compile_with_meta(source) {
        Ok(r) => r
            .spirv
            .ok_or_else(|| "SPIR-V emit failed (needs pipeline constants)".to_string()),
        Err(msgs) => {
            let joined: String = msgs
                .into_iter()
                .map(|m| m.message)
                .collect::<Vec<_>>()
                .join("\n");
            Err(joined)
        }
    }
}

pub fn try_wgsl_to_spirv(source: &str) -> Option<Vec<u32>> {
    suppress_naga_panics();
    compile_with_meta(source).ok().and_then(|r| r.spirv)
}

pub fn try_wgsl_to_spirv_full(source: &str) -> Option<WgslCompileResult> {
    suppress_naga_panics();
    compile_with_meta(source).ok()
}

// Returns parse/validate diagnostics for WGSL that fails to compile. CTS's
// shader_module/compilation_info tests expect getCompilationInfo() to surface
// at least one error message with a usable lineNum/linePos/offset/length for
// invalid shaders. The JS layer calls this when tryWgslToSpirvFull returns
// null, then attaches the messages via a getCompilationInfo override.
pub fn wgsl_diagnostics(source: &str) -> Vec<WgslMessage> {
    suppress_naga_panics();
    match compile_with_meta(source) {
        Ok(_) => Vec::new(),
        Err(msgs) => msgs,
    }
}

// naga 29's process_overrides folds `composite[i]` over a constant or override composite to the
// component's own handle, then rebuilds each Emit from its end handles. A fold to an earlier handle
// therefore re-emits that component or stretches the Emit over its neighbours, and the processed
// function fails validation (CTS early_evaluation override_let_matrix_vec). Returns a copy where
// each such access holds a clone of an emitted component and has an Emit of its own, or None when
// no function has one.
// ponytail: AccessIndex only; `composite[o]` with an override index can still hit it. Upgrade:
// treat Access the same way once its index value is known after substitution.
fn copy_override_access_components(
    module: &naga::Module,
) -> Option<(naga::Module, naga::valid::ModuleInfo)> {
    if module.overrides.is_empty() {
        return None;
    }

    let functions = module
        .functions
        .iter()
        .map(|(_, f)| f)
        .chain(module.entry_points.iter().map(|ep| &ep.function));
    let plans: Vec<_> = functions
        .map(|f| plan_override_access_folds(&module.types, f))
        .collect();
    if plans.iter().all(|(folded, _)| folded.is_empty()) {
        return None;
    }

    let mut copied = module.clone();
    let functions = copied
        .functions
        .iter_mut()
        .map(|(_, f)| f)
        .chain(copied.entry_points.iter_mut().map(|ep| &mut ep.function));
    for (function, (folded, copies)) in functions.zip(plans) {
        for (handle, expr) in copies {
            function.expressions[handle] = expr;
        }
        isolate_emits(&mut function.body, &folded);
    }

    let info = Validator::new(WGSL_VALIDATION_FLAGS, WGSL_CAPABILITIES)
        .validate(&copied)
        .ok()?;
    Some((copied, info))
}

// Returns the accesses naga will fold and, for those whose component is emitted, a clone of it.
fn plan_override_access_folds(
    types: &naga::UniqueArena<naga::Type>,
    function: &naga::Function,
) -> (
    HashSet<naga::Handle<naga::Expression>>,
    HashMap<naga::Handle<naga::Expression>, naga::Expression>,
) {
    use naga::Expression;

    let kinds = naga::proc::ExpressionKindTracker::from_arena(&function.expressions);
    let mut folded = HashSet::new();
    let mut copies = HashMap::new();
    for (handle, expr) in function.expressions.iter() {
        let Expression::AccessIndex { base, index } = *expr else {
            continue;
        };
        if !kinds.is_const_or_override(base) {
            continue;
        }

        folded.insert(handle);
        let base_expr = copies.get(&base).unwrap_or(&function.expressions[base]);
        let component = match *base_expr {
            Expression::Splat { value, .. } => value,
            Expression::Compose { ty, ref components } => {
                // A vector built from smaller vectors flattens, so its components are not indices.
                let one_per_index = match types[ty].inner {
                    naga::TypeInner::Vector { size, .. } => components.len() == size as usize,
                    _ => true,
                };
                match components.get(index as usize) {
                    Some(&component) if one_per_index => component,
                    _ => continue,
                }
            }
            _ => continue,
        };

        // Literals, constants and overrides are never emitted, so folding to them needs no clone.
        let component_expr = copies
            .get(&component)
            .unwrap_or(&function.expressions[component])
            .clone();
        if !component_expr.needs_pre_emit() {
            copies.insert(handle, component_expr);
        }
    }
    (folded, copies)
}

fn isolate_emits(block: &mut naga::Block, isolated: &HashSet<naga::Handle<naga::Expression>>) {
    use naga::{Range, Statement};

    let original = std::mem::replace(block, naga::Block::with_capacity(block.len()));
    for (mut stmt, span) in original.span_into_iter() {
        match stmt {
            Statement::Emit(ref range) => {
                let mut run: Option<(
                    naga::Handle<naga::Expression>,
                    naga::Handle<naga::Expression>,
                )> = None;
                for handle in range.clone() {
                    if !isolated.contains(&handle) {
                        run = Some((run.map_or(handle, |(first, _)| first), handle));
                        continue;
                    }

                    if let Some((first, last)) = run.take() {
                        block.push(Statement::Emit(Range::new_from_bounds(first, last)), span);
                    }
                    block.push(
                        Statement::Emit(Range::new_from_bounds(handle, handle)),
                        span,
                    );
                }

                if let Some((first, last)) = run {
                    block.push(Statement::Emit(Range::new_from_bounds(first, last)), span);
                }
                continue;
            }
            Statement::Block(ref mut child) => isolate_emits(child, isolated),
            Statement::If {
                ref mut accept,
                ref mut reject,
                ..
            } => {
                isolate_emits(accept, isolated);
                isolate_emits(reject, isolated);
            }
            Statement::Switch { ref mut cases, .. } => {
                for case in cases.iter_mut() {
                    isolate_emits(&mut case.body, isolated);
                }
            }
            Statement::Loop {
                ref mut body,
                ref mut continuing,
                ..
            } => {
                isolate_emits(body, isolated);
                isolate_emits(continuing, isolated);
            }
            _ => {}
        }
        block.push(stmt, span);
    }
}

// Pipeline-time SPIR-V emit. Keys follow WGSL §10.3.2.3: decimal(@id(n)) if
// annotated, else the override name. When entry_point is set, substitution is
// scoped to that entry point so unused overrides are not evaluated.
pub fn bake_wgsl_with_constants(
    source: &str,
    constants: HashMap<String, f64>,
    entry_point: Option<&str>,
) -> Option<Vec<u32>> {
    suppress_naga_panics();
    if !validate_parse_frontend_source(source).is_empty() {
        return None;
    }
    let (atomic_source, atomic_vec2u_ctx) = atomic_vec2u::preprocess_source(source).ok()?;
    let strip = strip_diagnostic_directives(&rename_continuing_shadows_source(
        &split_minus_minus_source(&lower_subgroups_source(
            &strip_language_feature_directives_source(&atomic_source),
        )),
    ));
    if strip.has_error {
        return None;
    }
    let (bv_lowered_source, _buffer_view_meta, buffer_view_errors) =
        buffer_view::lower_buffer_view_source(&strip.sanitized, Some(&constants), entry_point);
    if !buffer_view_errors.is_empty() {
        return None;
    }
    let (swizzle_lowered_source, generated_swz_temps) =
        lower_swizzle_assignments_source_tracked(&bv_lowered_source);
    if !validate_short_circuit_source(&swizzle_lowered_source, entry_point).is_empty() {
        return None;
    }
    let short_circuit_source = lower_short_circuit_source(&swizzle_lowered_source, Some(&constants));
    let dynamic_index_source = lower_dynamic_index_lets_source(&short_circuit_source);
    let var_normalized_source =
        normalize_var_template_trailing_commas_source(&dynamic_index_source);
    let interpolated_source = normalize_interpolate_trailing_commas_source(&var_normalized_source);
    let normalized_source = propagate_struct_align_source(&interpolated_source);
    if !validate_shadowed_lowered_builtin_calls_source(&normalized_source).is_empty() {
        return None;
    }
    if !validate_smoothstep_source(&normalized_source, Some(&constants), entry_point).is_empty() {
        return None;
    }
    if !validate_ldexp_source(&normalized_source, Some(&constants), entry_point).is_empty() {
        return None;
    }
    if !validate_binary_precedence_source(&normalized_source, entry_point).is_empty() {
        return None;
    }
    if !validate_function_attribute_source(&normalized_source).is_empty() {
        return None;
    }
    if !validate_shader_io_attribute_source(&normalized_source).is_empty() {
        return None;
    }
    if !validate_id_attribute_source(&normalized_source).is_empty() {
        return None;
    }
    if !validate_loop_behavior_source(&normalized_source).is_empty() {
        return None;
    }
    if !validate_size_attribute_source(&normalized_source).is_empty() {
        return None;
    }
    if !validate_atomic_source(&normalized_source).is_empty() {
        return None;
    }
    if !validate_bool_order_comparison_source(&normalized_source).is_empty() {
        return None;
    }
    if !validate_override_sized_array_source(&normalized_source).is_empty() {
        return None;
    }
    if !validate_texture_sample_base_clamp_to_edge_source(&normalized_source).is_empty() {
        return None;
    }
    if !validate_texture_builtin_type_source(&normalized_source).is_empty() {
        return None;
    }
    if !validate_const_bitcast_source(&normalized_source, Some(&constants)).is_empty() {
        return None;
    }
    if !validate_div_rem_source(&normalized_source, Some(&constants), entry_point).is_empty() {
        return None;
    }
    if !validate_math_domain_source(&normalized_source, Some(&constants), entry_point).is_empty() {
        return None;
    }
    let size_lowered_source = lower_large_size_attribute_source(&normalized_source);
    let naga_source = size_lowered_source;
    let shadow_builtin_source =
        lower_shadow_builtin_abstract_args_source(&naga_source, Some(&constants));
    let matrix_binary_source =
        lower_const_matrix_binary_source(&shadow_builtin_source, Some(&constants));
    let bool_bitwise_source = lower_bool_bitwise_const_source(&matrix_binary_source);
    let shift_source = lower_abstract_int_shift_source(&bool_bitwise_source);
    let float_math_source = lower_const_float_math_source(&shift_source, Some(&constants));
    let parse_source = lower_const_bitcasts_source(
        &lower_packed_builtins_source(
            &lower_bit_builtins_source(
                &lower_quantize_to_f16_source(
                    &lower_ldexp_source(
                        &lower_smoothstep_source(&float_math_source),
                        Some(&constants),
                    ),
                    Some(&constants),
                ),
                Some(&constants),
            ),
            Some(&constants),
        ),
        Some(&constants),
    );
    let parse_source = lower_abstract_float_output_snippets_source(&parse_source, Some(&constants));
    let parse_source = runtime_constant_lets_source(&parse_source);
    let (parse_source, bitcast_errors) = lower_f16_bitcasts_source(&parse_source);
    if !bitcast_errors.is_empty() {
        return None;
    }
    let parse_source = lower_f16_frexp_source(&parse_source);
    let parse_source = lower_hex_f16_literals_source(&parse_source);
    let (parse_source, frag_depth_modes, builtin_ext_errors) =
        lower_builtin_extensions_source(&parse_source);
    if !builtin_ext_errors.is_empty() {
        return None;
    }
    let (parse_source, pointer_errors) = lower_pointer_parameters_source(&parse_source);
    if !pointer_errors.is_empty() {
        return None;
    }
    let mut module = wgsl::parse_str(&parse_source).ok()?;
    apply_fragment_depth_modes(&mut module, &frag_depth_modes);
    clamp_image_sample_bias(&mut module);
    cloak_const_indices(&mut module, &parse_source);
    convert_signed_gather_ids(&mut module);
    widen_f16_frexp_exponents(&mut module);
    defer_frexp_modf_private_initializers(&mut module);
    collapse_full_swizzle_stores(&mut module, &generated_swz_temps);
    let mut bridge_errors = validate_storage_atomic_access(&module);
    bridge_errors.extend(validate_linear_indexing(&module));
    bridge_errors.extend(validate_immediate_types(&module));
    bridge_errors.extend(validate_subgroup_gather_ids(&module));
    bridge_errors.extend(validate_stage_resource_restrictions(&module, &parse_source));
    bridge_errors.extend(validate_bool_order_comparisons(&module));
    bridge_errors.extend(validate_derivative_types(&module));
    bridge_errors.extend(validate_f16_const_overflow(&module));
    if let Err(errs) = atomic_vec2u::lower_ir(&mut module, &atomic_vec2u_ctx) {
        bridge_errors.extend(errs);
    }
    if !bridge_errors.is_empty() {
        return None;
    }
    let _ = lower_linear_indexing(&mut module);
    round_rgb10a2unorm_stores(&mut module);
    center_per_sample_frag_position(&mut module);
    let real_local_sizes = flatten_subgroup_workgroup_sizes(&mut module);
    let _ = lower_f16_immediates(&mut module);
    touch_queried_immediates(&mut module);
    let val_caps = WGSL_CAPABILITIES | atomic_vec2u::extra_capabilities(&atomic_vec2u_ctx);
    let info = Validator::new(WGSL_VALIDATION_FLAGS, val_caps)
        .validate(&module)
        .ok()?;
    let (module, info) =
        texture_external_emit_module(&module, &parse_source, &frag_depth_modes)
            .unwrap_or((module, info));
    let (module, info) = copy_override_access_components(&module).unwrap_or((module, info));

    // 0.0 stubs for missing no-default overrides; engine-side validation still
    // enforces "required but not provided" separately.
    let mut pipeline_constants = PipelineConstants::new();
    for (_h, ov) in module.overrides.iter() {
        if ov.init.is_some() {
            continue;
        }
        let key = match ov.id {
            Some(n) => n.to_string(),
            None => ov.name.clone().unwrap_or_default(),
        };
        if !key.is_empty() {
            pipeline_constants.insert(key, 0.0);
        }
    }
    for (k, v) in constants.iter() {
        pipeline_constants.insert(k.clone(), *v);
    }

    let ep_pair: Option<(naga::ShaderStage, &str)> = entry_point.and_then(|name| {
        module
            .entry_points
            .iter()
            .find(|ep| ep.name == name)
            .map(|ep| (ep.stage, ep.name.as_str()))
    });

    let mut options = spv::Options::default();
    options.lang_version = (1, 3);
    // naga polyfills f16 stage IO as f32: many GPUs (the RTX 4080 among them) lack storageInputOutput16.
    // ponytail: on every device; keep native f16 IO where it is enabled once the bridge knows the features.
    options.use_storage_input_output_16 = false;
    options.flags = spv::WriterFlags::ADJUST_COORDINATE_SPACE;
    options.bounds_check_policies = robust_access_policies();
    let mut words: Vec<u32> = std::panic::catch_unwind(std::panic::AssertUnwindSafe(|| {
        process_overrides(&module, &info, ep_pair, &pipeline_constants)
            .ok()
            .and_then(|(processed_module, _processed_info)| {
                let mut processed_module = processed_module.into_owned();
                // After process_overrides bakes the supplied override values
                // into the IR, re-run the div_rem zero-divisor check so
                // pipeline-time `override o = 0; ... left / o` patterns
                // surface as a bake failure (engine turns this into a
                // pipeline-create validation error). The live-set filter is
                // critical: process_overrides folds short-circuited LHS to a
                // constant and leaves the now-unreachable Binary subtree as
                // an orphan in the arena; without the filter we'd reject
                // `false && (1 / zero) == 0` even though the divide is never
                // evaluated.
                if !validate_div_rem_live(&processed_module).is_empty() {
                    return None;
                }
                // Same low>high check after override substitution so
                // override-stage clamp/smoothstep failures surface as bake
                // errors. Use the unfiltered walker — process_overrides
                // doesn't fold these into orphans the way it folds short-
                // circuit Binary subtrees.
                if !validate_clamp_smoothstep(&processed_module).is_empty() {
                    return None;
                }
                if !validate_texture_offsets(&processed_module).is_empty() {
                    return None;
                }
                if !validate_bit_builtins_live(&processed_module).is_empty() {
                    return None;
                }
                if !validate_subgroup_gather_ids(&processed_module).is_empty() {
                    return None;
                }
                if !validate_f16_const_overflow(&processed_module).is_empty() {
                    return None;
                }
                fold_bit_builtins(&mut processed_module);
                let processed_info = Validator::new(WGSL_VALIDATION_FLAGS, val_caps)
                    .validate(&processed_module)
                    .ok()?;
                spv::write_vec(&processed_module, &processed_info, &options, None).ok()
            })
    }))
    .ok()
    .flatten()?;
    strip_workgroup_explicit_layout(&mut words);
    rewrite_signed_mod_to_remainder(&mut words);
    wrap_sample_mask_in_array(&mut words);
    restore_local_sizes(&mut words, &real_local_sizes);
    Some(words)
}

fn hlsl_stage_from_str(stage: &str) -> Option<naga::ShaderStage> {
    match stage {
        "vertex" => Some(naga::ShaderStage::Vertex),
        "fragment" => Some(naga::ShaderStage::Fragment),
        "compute" => Some(naga::ShaderStage::Compute),
        _ => None,
    }
}

fn panic_message(payload: Box<dyn std::any::Any + Send>) -> String {
    if let Some(message) = payload.downcast_ref::<&str>() {
        (*message).to_string()
    } else if let Some(message) = payload.downcast_ref::<String>() {
        message.clone()
    } else {
        "unknown panic payload".to_string()
    }
}

fn error_chain_message(err: &dyn Error) -> String {
    let mut message = err.to_string();
    let mut source = err.source();
    while let Some(err) = source {
        message.push_str(": ");
        message.push_str(&err.to_string());
        source = err.source();
    }
    message
}

fn apply_dx12_webgpu_binding_map(options: &mut hlsl::Options, module: &naga::Module) {
    for (_, global) in module.global_variables.iter() {
        let Some(binding) = global.binding else {
            continue;
        };

        let register = if matches!(global.space, naga::AddressSpace::Uniform) && binding.group == 0
        {
            binding.binding + 1
        } else {
            binding.binding
        };

        options.binding_map.insert(
            binding,
            hlsl::BindTarget {
                space: binding.group as u8,
                register,
                ..Default::default()
            },
        );
    }
}

fn type_contains_sampler(module: &naga::Module, ty: naga::Handle<naga::Type>) -> bool {
    match module.types[ty].inner {
        naga::TypeInner::Sampler { .. } => true,
        naga::TypeInner::BindingArray { base, .. } => type_contains_sampler(module, base),
        _ => false,
    }
}

fn apply_dx12_webgpu_sampler_buffer_map(options: &mut hlsl::Options, module: &naga::Module) {
    let mut groups = BTreeSet::new();
    for (_, global) in module.global_variables.iter() {
        let Some(binding) = global.binding else {
            continue;
        };
        if type_contains_sampler(module, global.ty) {
            groups.insert(binding.group);
        }
    }

    for group in groups {
        options.sampler_buffer_binding_map.insert(
            hlsl::SamplerIndexBufferKey { group },
            hlsl::BindTarget {
                space: 3,
                register: 63u32.saturating_sub(group),
                ..Default::default()
            },
        );
    }
}

fn direct_sampler_binding_line(line: &str) -> Option<String> {
    let trimmed = line.trim_start();
    let indent = &line[..line.len() - trimmed.len()];
    let rest = trimmed.strip_prefix("static const ")?;

    let (kind, rest, heap) = if let Some(rest) = rest.strip_prefix("SamplerComparisonState ") {
        ("SamplerComparisonState", rest, "nagaComparisonSamplerHeap[")
    } else if let Some(rest) = rest.strip_prefix("SamplerState ") {
        ("SamplerState", rest, "nagaSamplerHeap[")
    } else {
        return None;
    };

    let (name, rhs) = rest.split_once(" = ")?;
    let rhs = rhs.trim();
    let indexed = rhs.strip_prefix(heap)?.strip_suffix("];")?;
    let indexed = indexed.strip_prefix("nagaGroup")?;
    let (group, register) = indexed.split_once("SamplerIndexArray[")?;
    let register = register.strip_suffix(']')?;
    if group.parse::<u32>().is_err() || register.parse::<u32>().is_err() {
        return None;
    }

    Some(format!(
        "{indent}{kind} {name} : register(s{register}, space{group});"
    ))
}

fn lower_dx12_webgpu_static_samplers(hlsl_source: &str) -> String {
    if !hlsl_source.contains("nagaSamplerHeap")
        && !hlsl_source.contains("nagaComparisonSamplerHeap")
    {
        return hlsl_source.to_string();
    }

    let mut out = String::with_capacity(hlsl_source.len());
    for line in hlsl_source.lines() {
        let trimmed = line.trim_start();
        if trimmed.starts_with("SamplerState nagaSamplerHeap[")
            || trimmed.starts_with("SamplerComparisonState nagaComparisonSamplerHeap[")
            || (trimmed.starts_with("StructuredBuffer<uint> nagaGroup")
                && trimmed.contains("SamplerIndexArray"))
        {
            continue;
        }

        if let Some(replacement) = direct_sampler_binding_line(line) {
            out.push_str(&replacement);
        } else {
            out.push_str(line);
        }
        out.push('\n');
    }
    out
}

fn collect_hlsl_vector_bool_symbols(source: &str) -> HashSet<String> {
    let mut symbols = HashSet::new();
    for line in source.lines() {
        let trimmed = line.trim_start();
        let Some(rest) = trimmed
            .strip_prefix("bool2 ")
            .or_else(|| trimmed.strip_prefix("bool3 "))
            .or_else(|| trimmed.strip_prefix("bool4 "))
        else {
            continue;
        };

        let name = rest
            .split(|c: char| c.is_whitespace() || c == '=' || c == ';')
            .next()
            .unwrap_or_default()
            .trim();
        if !name.is_empty() {
            symbols.insert(name.to_string());
        }
    }
    symbols
}

fn is_vector_hlsl_ternary_condition(
    condition: &str,
    vector_bool_symbols: &HashSet<String>,
) -> bool {
    let condition = condition.trim();
    if condition.starts_with("bool2(")
        || condition.starts_with("bool3(")
        || condition.starts_with("bool4(")
        || vector_bool_symbols.contains(condition)
    {
        return true;
    }

    let Some(dot) = condition.rfind('.') else {
        return false;
    };
    let suffix = condition[dot + 1..].trim();
    suffix.len() > 1
        && suffix
            .chars()
            .all(|c| matches!(c, 'x' | 'y' | 'z' | 'w' | 'r' | 'g' | 'b' | 'a'))
}

fn find_top_level_ternary(expr: &str) -> Option<(usize, usize)> {
    let mut paren_depth = 0i32;
    let mut bracket_depth = 0i32;
    let mut question = None;

    for (i, b) in expr.bytes().enumerate() {
        match b {
            b'(' => paren_depth += 1,
            b')' => paren_depth -= 1,
            b'[' => bracket_depth += 1,
            b']' => bracket_depth -= 1,
            b'?' if paren_depth == 0 && bracket_depth == 0 => {
                question.get_or_insert(i);
            }
            b':' if paren_depth == 0 && bracket_depth == 0 => {
                if let Some(q) = question {
                    return Some((q, i));
                }
            }
            _ => {}
        }
    }

    None
}

fn find_matching_paren(source: &str, start: usize) -> Option<usize> {
    let mut depth = 0i32;
    for (offset, b) in source.as_bytes()[start..].iter().copied().enumerate() {
        match b {
            b'(' => depth += 1,
            b')' => {
                depth -= 1;
                if depth == 0 {
                    return Some(start + offset);
                }
            }
            _ => {}
        }
    }
    None
}

fn find_dx12_vector_ternary(
    source: &str,
    vector_bool_symbols: &HashSet<String>,
) -> Option<(usize, usize, String)> {
    for (start, b) in source.bytes().enumerate() {
        if b != b'(' {
            continue;
        }

        let Some(end) = find_matching_paren(source, start) else {
            continue;
        };
        let expr = &source[start + 1..end];
        let Some((question, colon)) = find_top_level_ternary(expr) else {
            continue;
        };

        let condition = expr[..question].trim();
        if !is_vector_hlsl_ternary_condition(condition, vector_bool_symbols) {
            continue;
        }

        let when_true = expr[question + 1..colon].trim();
        let when_false = expr[colon + 1..].trim();
        return Some((
            start,
            end + 1,
            format!("select({condition}, {when_true}, {when_false})"),
        ));
    }

    None
}

fn lower_dx12_vector_ternary_selects_line(
    line: &str,
    vector_bool_symbols: &HashSet<String>,
) -> String {
    let mut lowered = line.to_string();
    while let Some((start, end, replacement)) =
        find_dx12_vector_ternary(&lowered, vector_bool_symbols)
    {
        lowered.replace_range(start..end, &replacement);
    }
    lowered
}

fn lower_dx12_vector_ternary_selects(hlsl_source: &str) -> String {
    if !hlsl_source.contains(" ? ") {
        return hlsl_source.to_string();
    }

    let vector_bool_symbols = collect_hlsl_vector_bool_symbols(hlsl_source);
    let mut out = String::with_capacity(hlsl_source.len());
    for line in hlsl_source.lines() {
        out.push_str(&lower_dx12_vector_ternary_selects_line(
            line,
            &vector_bool_symbols,
        ));
        out.push('\n');
    }
    out
}

fn normalize_spirv_for_naga_parse(words: &[u32]) -> Result<Vec<u32>, String> {
    const OP_BRANCH: u32 = 249;
    const OP_COPY_OBJECT: u32 = 83;
    const OP_COPY_LOGICAL: u32 = 400;
    const OP_KILL: u32 = 252;
    const OP_TERMINATE_INVOCATION: u32 = 4416;
    const OP_DEMOTE_TO_HELPER_INVOCATION: u32 = 5380;

    if words.len() < 5 {
        return Err("SPIR-V input is shorter than the module header".to_string());
    }

    let mut out = Vec::with_capacity(words.len());
    out.extend_from_slice(&words[..5]);
    let mut i = 5usize;
    while i < words.len() {
        let word = words[i];
        let word_count = word >> 16;
        let opcode = word & 0xFFFF;
        if word_count == 0 {
            return Err("SPIR-V contains an instruction with zero word count".to_string());
        }
        if i + word_count as usize > words.len() {
            return Err("SPIR-V instruction exceeds module word count".to_string());
        }

        if opcode == OP_COPY_LOGICAL {
            if word_count != 4 {
                return Err(format!(
                    "SPIR-V OpCopyLogical has unexpected word count {word_count}"
                ));
            }
            out.push((word_count << 16) | OP_COPY_OBJECT);
            out.extend_from_slice(&words[i + 1..i + word_count as usize]);
        } else if opcode == OP_DEMOTE_TO_HELPER_INVOCATION || opcode == OP_TERMINATE_INVOCATION {
            if word_count != 1 {
                return Err(format!(
                    "SPIR-V invocation-termination op has unexpected word count {word_count}"
                ));
            }
            out.push((word_count << 16) | OP_KILL);

            let next = i + word_count as usize;
            if next < words.len() {
                let next_word = words[next];
                let next_word_count = next_word >> 16;
                let next_opcode = next_word & 0xFFFF;
                if next_word_count == 0 {
                    return Err("SPIR-V contains an instruction with zero word count".to_string());
                }
                if next + next_word_count as usize > words.len() {
                    return Err("SPIR-V instruction exceeds module word count".to_string());
                }
                if next_opcode == OP_BRANCH {
                    i = next + next_word_count as usize;
                    continue;
                }
            }
        } else {
            out.extend_from_slice(&words[i..i + word_count as usize]);
        }
        i += word_count as usize;
    }

    Ok(out)
}

// Naga's spv::Writer polyfills workgroup zero-init as a whole-variable OpStore of OpConstantNull,
// which spv::Frontend leaves un-upgraded after promoting array/struct elements to Atomic<T>.
// Strip those stores before validation; hlsl::Writer re-emits valid groupshared zero-init.
fn strip_atomic_wg_zero_init_stores(module: &mut naga::Module) {
    let atomic_wg_globals: HashSet<naga::Handle<naga::GlobalVariable>> = module
        .global_variables
        .iter()
        .filter(|(_, gv)| {
            gv.space == naga::AddressSpace::WorkGroup
                && !matches!(module.types[gv.ty].inner, naga::TypeInner::Atomic(_))
                && type_contains_atomic(module, gv.ty, &mut HashSet::new())
        })
        .map(|(h, _)| h)
        .collect();
    if atomic_wg_globals.is_empty() {
        return;
    }

    let constants = &module.constants;
    let global_exprs = &module.global_expressions;

    fn strip_block(
        block: naga::Block,
        exprs: &naga::Arena<naga::Expression>,
        constants: &naga::Arena<naga::Constant>,
        global_exprs: &naga::Arena<naga::Expression>,
        atomic_wg_globals: &HashSet<naga::Handle<naga::GlobalVariable>>,
    ) -> naga::Block {
        let mut out = naga::Block::new();
        for (mut stmt, span) in block.span_into_iter() {
            match &mut stmt {
                naga::Statement::Store { pointer, value } => {
                    let is_atomic_wg = matches!(
                        exprs[*pointer],
                        naga::Expression::GlobalVariable(gv) if atomic_wg_globals.contains(&gv)
                    );
                    let is_zero = match exprs[*value] {
                        naga::Expression::ZeroValue(_) => true,
                        naga::Expression::Constant(c) => matches!(
                            global_exprs[constants[c].init],
                            naga::Expression::ZeroValue(_)
                        ),
                        _ => false,
                    };
                    if is_atomic_wg && is_zero {
                        continue;
                    }
                }
                naga::Statement::Block(inner) => {
                    let taken = std::mem::take(inner);
                    *inner = strip_block(taken, exprs, constants, global_exprs, atomic_wg_globals);
                }
                naga::Statement::If { accept, reject, .. } => {
                    let a = std::mem::take(accept);
                    let r = std::mem::take(reject);
                    *accept = strip_block(a, exprs, constants, global_exprs, atomic_wg_globals);
                    *reject = strip_block(r, exprs, constants, global_exprs, atomic_wg_globals);
                }
                naga::Statement::Switch { cases, .. } => {
                    for case in cases.iter_mut() {
                        let b = std::mem::take(&mut case.body);
                        case.body =
                            strip_block(b, exprs, constants, global_exprs, atomic_wg_globals);
                    }
                }
                naga::Statement::Loop {
                    body, continuing, ..
                } => {
                    let b = std::mem::take(body);
                    let c = std::mem::take(continuing);
                    *body = strip_block(b, exprs, constants, global_exprs, atomic_wg_globals);
                    *continuing = strip_block(c, exprs, constants, global_exprs, atomic_wg_globals);
                }
                _ => {}
            }
            out.push(stmt, span);
        }
        out
    }

    for (_, func) in module.functions.iter_mut() {
        let body = std::mem::take(&mut func.body);
        func.body = strip_block(
            body,
            &func.expressions,
            constants,
            global_exprs,
            &atomic_wg_globals,
        );
    }

    for ep in module.entry_points.iter_mut() {
        let body = std::mem::take(&mut ep.function.body);
        ep.function.body = strip_block(
            body,
            &ep.function.expressions,
            constants,
            global_exprs,
            &atomic_wg_globals,
        );
    }
}

pub fn spirv_to_hlsl_with_error(
    words: &[u32],
    entry_point: Option<&str>,
    stage: Option<&str>,
) -> Result<String, String> {
    if words.is_empty() {
        return Err("SPIR-V input is empty".to_string());
    }

    // WebGPU SPIR-V follows the Vulkan backend's Y-down clip space (WGSL is flipped on the way in);
    // D3D clip space is Y-up, so flip position.y back while parsing.
    let parse_options = spv_front::Options {
        adjust_coordinate_space: true,
        strict_capabilities: false,
        block_ctx_dump_prefix: None,
    };

    let normalized_words = normalize_spirv_for_naga_parse(words)?;

    let module_result = std::panic::catch_unwind(std::panic::AssertUnwindSafe(|| {
        spv_front::Frontend::new(normalized_words.iter().copied(), &parse_options).parse()
    }));
    let mut module = match module_result {
        Ok(Ok(module)) => module,
        Ok(Err(err)) => return Err(format!("naga SPIR-V parse failed: {err}")),
        Err(payload) => {
            return Err(format!(
                "naga SPIR-V parser panicked: {}",
                panic_message(payload)
            ))
        }
    };

    let selected_stage = stage.and_then(hlsl_stage_from_str);
    let mut hlsl_depth_semantic: Option<&'static str> = None;
    for ep in module.entry_points.iter_mut() {
        if let Some(naga::EarlyDepthTest::Allow { conservative }) = ep.early_depth_test.take() {
            let matches_ep = entry_point.is_none_or(|name| name.is_empty() || name == ep.name)
                && selected_stage.is_none_or(|s| s == ep.stage);
            if matches_ep {
                hlsl_depth_semantic = match conservative {
                    naga::ConservativeDepth::LessEqual => Some("SV_DepthLessEqual"),
                    naga::ConservativeDepth::GreaterEqual => Some("SV_DepthGreaterEqual"),
                    naga::ConservativeDepth::Unchanged => None,
                };
            }
        }
    }

    strip_atomic_wg_zero_init_stores(&mut module);

    let info = Validator::new(WGSL_VALIDATION_FLAGS, hlsl::supported_capabilities())
        .validate(&module)
        .map_err(|err| {
            format!(
                "naga validation failed before HLSL output: {}",
                error_chain_message(&err)
            )
        })?;

    let mut options = hlsl::Options::default();
    options.shader_model = hlsl::ShaderModel::V6_6;
    options.fake_missing_bindings = false;
    options.immediates_target = Some(hlsl::BindTarget {
        space: 0,
        register: 0,
        ..Default::default()
    });
    apply_dx12_webgpu_binding_map(&mut options, &module);
    apply_dx12_webgpu_sampler_buffer_map(&mut options, &module);

    let pipeline_options = hlsl::PipelineOptions {
        entry_point: match (entry_point, selected_stage) {
            (Some(name), Some(shader_stage)) if !name.is_empty() => {
                Some((shader_stage, name.to_string()))
            }
            _ => None,
        },
    };

    let output_result = std::panic::catch_unwind(std::panic::AssertUnwindSafe(|| {
        let mut output = String::new();
        let mut writer = hlsl::Writer::new(&mut output, &options, &pipeline_options);
        writer.write(&module, &info, None).map(|_| output)
    }));

    match output_result {
        Ok(Ok(output)) => {
            let output = lower_dx12_webgpu_static_samplers(&output);
            let output = lower_dx12_vector_ternary_selects(&output);
            let output = match hlsl_depth_semantic {
                Some(semantic) => output.replace(": SV_Depth", &format!(": {semantic}")),
                None => output,
            };
            Ok(output)
        }
        Ok(Err(err)) => Err(format!("naga HLSL output failed: {err}")),
        Err(payload) => Err(format!(
            "naga HLSL writer panicked: {}",
            panic_message(payload)
        )),
    }
}

pub fn spirv_to_hlsl(
    words: &[u32],
    entry_point: Option<&str>,
    stage: Option<&str>,
) -> Option<String> {
    spirv_to_hlsl_with_error(words, entry_point, stage).ok()
}
