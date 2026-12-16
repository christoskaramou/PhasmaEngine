use std::collections::{BTreeMap, HashMap, HashSet, VecDeque};

use crate::{
    blank_preserving_newlines, enable_directive_lists_extension, find_keyword_from,
    find_matching_angle, find_matching_delimiter, is_ident_char, skip_ws_and_comments,
    split_top_level_type_args, swizzle_indices, trim_outer_parens, wgsl_error_at, WgslMessage,
};

#[derive(Default, Clone)]
pub struct BufferViewMeta {
    pub ep_min_binding_sizes: HashMap<(String, String), u64>,
}

#[derive(Clone, Copy, PartialEq, Eq, Debug, Hash)]
enum AddrSpace {
    Storage,
    Uniform,
    Workgroup,
    Private,
    Function,
    Immediate,
}

#[derive(Clone, Copy, PartialEq, Eq, Debug, Hash)]
enum AccessMode {
    Read,
    ReadWrite,
    Write,
}

#[derive(Clone, Copy, PartialEq, Eq, Debug, Hash)]
enum ScalarTy {
    U32,
    I32,
    F32,
    F16,
    Bool,
}

impl ScalarTy {
    fn size(self) -> u64 {
        match self {
            ScalarTy::F16 => 2,
            ScalarTy::U32 | ScalarTy::I32 | ScalarTy::F32 => 4,
            ScalarTy::Bool => 0,
        }
    }

    fn wgsl(self) -> &'static str {
        match self {
            ScalarTy::U32 => "u32",
            ScalarTy::I32 => "i32",
            ScalarTy::F32 => "f32",
            ScalarTy::F16 => "f16",
            ScalarTy::Bool => "bool",
        }
    }

    fn is_host_shareable(self) -> bool {
        self != ScalarTy::Bool
    }
}

#[derive(Clone, PartialEq, Eq, Debug, Hash)]
enum BufferSpec {
    Unsized,
    SizedConst(u64),
    SizedOverride {
        expr: String,
        canonical_override: Option<String>,
        resolved: Option<i128>,
    },
}

#[derive(Clone, PartialEq, Eq, Debug)]
enum ResolvedType {
    Buffer(BufferSpec),
    Ptr {
        space: AddrSpace,
        pointee: Box<ResolvedType>,
        access: AccessMode,
    },
    Scalar(ScalarTy),
    Vector(u32, ScalarTy),
    Matrix(u32, u32, ScalarTy),
    Array {
        elem: Box<ResolvedType>,
        count: u32,
        stride: u64,
    },
    RuntimeArray {
        elem: Box<ResolvedType>,
        stride: u64,
    },
    Struct(String),
    Atomic(Box<ResolvedType>),
    Other(String),
}

#[derive(Clone, Debug)]
struct StructMemberInfo {
    name: String,
    ty: ResolvedType,
    offset: u64,
}

#[derive(Clone, Debug)]
struct StructInfo {
    members: Vec<StructMemberInfo>,
    align: u64,
    size: Option<u64>,
    array_offset: Option<u64>,
    runtime_elem_stride: Option<u64>,
    host_shareable: bool,
    contains_buffer: bool,
    layout_error: Option<String>,
}

#[derive(Clone, Debug)]
struct OverrideDecl {
    name: String,
    id: Option<u32>,
    ty: Option<String>,
    default_expr: Option<String>,
}

#[derive(Clone, Debug)]
enum IntEval {
    Const(i128),
    Override {
        val: Option<i128>,
        single_override: Option<String>,
    },
    NonConst,
    TypeError(String),
}

#[derive(Clone, Debug)]
struct BufferVarInfo {
    name: String,
    space: AddrSpace,
    access: AccessMode,
    spec: BufferSpec,
    ty_span: (usize, usize),
}

#[derive(Clone, Debug)]
struct FnParamInfo {
    attrs: String,
    name: String,
    ty_str: String,
    ty: ResolvedType,
}

#[derive(Clone, Debug)]
struct FnDeclInfo {
    decl_start: usize,
    body_open: usize,
    body_close: usize,
    name: String,
    is_entry_point: bool,
    params: Vec<FnParamInfo>,
    ret_ty_str: Option<String>,
    has_buffer_param: bool,
}

#[derive(Clone, Debug)]
struct BufferBinding {
    root_var: String,
    space: AddrSpace,
    access: AccessMode,
    spec: BufferSpec,
    declared_spec: BufferSpec,
}

#[derive(Clone, Debug)]
enum ViewLen {
    Expr(String),
    Remaining { buf_len: String },
}

#[derive(Clone, Debug)]
struct ViewBinding {
    root_var: String,
    space: AddrSpace,
    access: AccessMode,
    ty: ResolvedType,
    off_expr: String,
    len: Option<ViewLen>,
}

#[derive(Clone, Debug)]
enum LocalBinding {
    BufferPtr(BufferBinding),
    ViewPtr(ViewBinding),
    LocalConst(ConvScalar),
    Shadowed,
}

#[derive(Clone, Debug)]
struct ResolvedAccess {
    root_var: String,
    space: AddrSpace,
    access: AccessMode,
    ty: ResolvedType,
    off_expr: String,
    len: Option<ViewLen>,
    swizzle: Option<Vec<usize>>,
    was_swizzled: bool,
    offset_check_expr: Option<String>,
}

#[derive(Clone, Debug)]
enum SpecViewLenMode {
    None,
    ExplicitParam,
    Remaining(String),
}

#[derive(Clone, Debug)]
enum SpecParamArg {
    Buffer(BufferBinding),
    View {
        root_var: String,
        space: AddrSpace,
        access: AccessMode,
        ty: ResolvedType,
        len_mode: SpecViewLenMode,
    },
}

fn round_up(value: u64, align: u64) -> u64 {
    if align <= 1 {
        return value;
    }
    value.div_ceil(align) * align
}

fn source_uses_buffer_view(scan: &str) -> bool {
    if find_keyword_from(scan, "bufferView", 0).is_some()
        || find_keyword_from(scan, "bufferArrayView", 0).is_some()
        || find_keyword_from(scan, "bufferLength", 0).is_some()
        || find_keyword_from(scan, "buffer", 0).is_some()
    {
        return true;
    }

    if scan.contains("ptr") && scan.contains("array") {
        let mut pos = 0usize;
        while let Some(ptr_pos) = find_keyword_from(scan, "ptr", pos) {
            pos = ptr_pos + 3;
            let bytes = scan.as_bytes();
            let p = skip_ws_and_comments(bytes, pos);
            if p < bytes.len() && bytes[p] == b'<' {
                if let Some(close) = find_matching_angle(scan, p) {
                    let inner = &scan[p + 1..close];
                    let parts = split_top_level_type_args(inner);
                    if parts.len() >= 2
                        && matches!(parts[0].trim(), "uniform" | "workgroup")
                        && parts[1].contains("array")
                    {
                        return true;
                    }
                }
            }
        }
    }

    false
}

fn is_ident_start_char(ch: char) -> bool {
    ch.is_ascii_alphabetic() || ch == '_' || (!ch.is_ascii() && ch.is_alphabetic())
}

fn is_ident_continue_char(ch: char) -> bool {
    ch.is_ascii_alphanumeric() || ch == '_' || (!ch.is_ascii() && ch.is_alphanumeric())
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

fn mask_comments_preserve_len_utf8(source: &str) -> String {
    let bytes = source.as_bytes();
    let mut out = String::with_capacity(source.len());
    let mut i = 0usize;

    while i < bytes.len() {
        if i + 1 < bytes.len() && bytes[i] == b'/' && bytes[i + 1] == b'/' {
            out.push(' ');
            out.push(' ');
            i += 2;
            while i < bytes.len() && bytes[i] != b'\n' {
                out.push(if bytes[i] == b'\r' { '\r' } else { ' ' });
                i += 1;
            }
            continue;
        }

        if i + 1 < bytes.len() && bytes[i] == b'/' && bytes[i + 1] == b'*' {
            out.push(' ');
            out.push(' ');
            i += 2;
            let mut depth = 1usize;
            while i < bytes.len() && depth > 0 {
                if i + 1 < bytes.len() && bytes[i] == b'/' && bytes[i + 1] == b'*' {
                    out.push(' ');
                    out.push(' ');
                    i += 2;
                    depth += 1;
                } else if i + 1 < bytes.len() && bytes[i] == b'*' && bytes[i + 1] == b'/' {
                    out.push(' ');
                    out.push(' ');
                    i += 2;
                    depth -= 1;
                } else {
                    out.push(if bytes[i] == b'\n' || bytes[i] == b'\r' {
                        bytes[i] as char
                    } else {
                        ' '
                    });
                    i += 1;
                }
            }
            continue;
        }

        if bytes[i] < 0x80 {
            out.push(bytes[i] as char);
            i += 1;
        } else {
            let ch = source[i..].chars().next().unwrap();
            out.push(ch);
            i += ch.len_utf8();
        }
    }

    out
}

fn is_plain_ident(s: &str) -> bool {
    let mut chars = s.chars();
    let Some(first) = chars.next() else {
        return false;
    };
    is_ident_start_char(first) && chars.all(is_ident_continue_char)
}

fn read_ident(source: &str, start: usize) -> Option<(&str, usize)> {
    if start >= source.len() || !source.is_char_boundary(start) {
        return None;
    }
    let mut iter = source[start..].char_indices();
    let (_, first) = iter.next()?;
    if !is_ident_start_char(first) {
        return None;
    }
    let mut end = start + first.len_utf8();
    for (rel, ch) in iter {
        if !is_ident_continue_char(ch) {
            break;
        }
        end = start + rel + ch.len_utf8();
    }
    Some((&source[start..end], end))
}

fn parse_addr_space(s: &str) -> Option<AddrSpace> {
    match s.trim() {
        "storage" => Some(AddrSpace::Storage),
        "uniform" => Some(AddrSpace::Uniform),
        "workgroup" => Some(AddrSpace::Workgroup),
        "private" => Some(AddrSpace::Private),
        "function" => Some(AddrSpace::Function),
        "immediate" => Some(AddrSpace::Immediate),
        _ => None,
    }
}

fn parse_access_mode(s: &str) -> Option<AccessMode> {
    match s.trim() {
        "read" => Some(AccessMode::Read),
        "read_write" => Some(AccessMode::ReadWrite),
        "write" => Some(AccessMode::Write),
        _ => None,
    }
}

fn default_access_mode(space: AddrSpace) -> AccessMode {
    match space {
        AddrSpace::Storage | AddrSpace::Uniform | AddrSpace::Immediate => AccessMode::Read,
        AddrSpace::Workgroup | AddrSpace::Private | AddrSpace::Function => AccessMode::ReadWrite,
    }
}

fn access_mode_allowed_for_ptr(space: AddrSpace, explicit: Option<AccessMode>) -> Option<AccessMode> {
    match (space, explicit) {
        (AddrSpace::Storage, None) => Some(AccessMode::Read),
        (AddrSpace::Storage, Some(AccessMode::Read)) => Some(AccessMode::Read),
        (AddrSpace::Storage, Some(AccessMode::ReadWrite)) => Some(AccessMode::ReadWrite),
        (AddrSpace::Storage, Some(AccessMode::Write)) => None,
        (AddrSpace::Uniform, None) => Some(AccessMode::Read),
        (AddrSpace::Uniform, Some(_)) => None,
        (AddrSpace::Workgroup, None) => Some(AccessMode::ReadWrite),
        (AddrSpace::Workgroup, Some(_)) => None,
        (AddrSpace::Private, None) => Some(AccessMode::ReadWrite),
        (AddrSpace::Private, Some(_)) => None,
        (AddrSpace::Function, None) => Some(AccessMode::ReadWrite),
        (AddrSpace::Function, Some(_)) => None,
        (AddrSpace::Immediate, None) => Some(AccessMode::Read),
        (AddrSpace::Immediate, Some(_)) => None,
    }
}

struct ConstEvalEnv<'a> {
    consts: HashMap<String, String>,
    const_tys: HashMap<String, String>,
    overrides: HashMap<String, OverrideDecl>,
    constants: Option<&'a HashMap<String, f64>>,
}

#[derive(Debug, Clone)]
enum ConvScalar {
    AbstractInt(i128),
    ConcreteI32(i128),
    ConcreteU32(i128),
    Float(f64),
    Bool(bool),
    Override(Option<f64>),
    NonConst,
    TypeError(String),
}

#[derive(Clone, Copy, PartialEq, Eq, Debug)]
enum IntKind {
    Abstract,
    I32,
    U32,
}

#[derive(Clone, Debug)]
enum TypedIntEval {
    Const(i128, IntKind),
    Override {
        val: Option<i128>,
        kind: IntKind,
        single_override: Option<String>,
    },
    NonConst,
    TypeError(String),
}

impl TypedIntEval {
    fn into_int_eval(self) -> IntEval {
        match self {
            TypedIntEval::Const(v, _) => IntEval::Const(v),
            TypedIntEval::Override {
                val,
                single_override,
                ..
            } => IntEval::Override {
                val,
                single_override,
            },
            TypedIntEval::NonConst => IntEval::NonConst,
            TypedIntEval::TypeError(e) => IntEval::TypeError(e),
        }
    }

    fn int_kind(&self) -> IntKind {
        match self {
            TypedIntEval::Const(_, k) | TypedIntEval::Override { kind: k, .. } => *k,
            TypedIntEval::NonConst | TypedIntEval::TypeError(_) => IntKind::Abstract,
        }
    }
}

fn bit_not_int(v: i128, kind: IntKind) -> i128 {
    match kind {
        IntKind::U32 => (!(v as u32)) as i128,
        IntKind::I32 => (!(v as i32)) as i128,
        IntKind::Abstract => !v,
    }
}

fn combine_int_kinds(a: IntKind, b: IntKind) -> IntKind {
    match (a, b) {
        (IntKind::U32, _) | (_, IntKind::U32) => IntKind::U32,
        (IntKind::I32, _) | (_, IntKind::I32) => IntKind::I32,
        (IntKind::Abstract, IntKind::Abstract) => IntKind::Abstract,
    }
}

fn coerce_const_typed_int(ty: Option<&str>, evaluated: TypedIntEval) -> TypedIntEval {
    match (ty, evaluated) {
        (Some("u32"), TypedIntEval::Const(v, IntKind::Abstract)) => {
            TypedIntEval::Const(v, IntKind::U32)
        }
        (Some("i32"), TypedIntEval::Const(v, IntKind::Abstract)) => {
            TypedIntEval::Const(v, IntKind::I32)
        }
        (_, other) => other,
    }
}

impl<'a> ConstEvalEnv<'a> {
    fn new(constants: Option<&'a HashMap<String, f64>>) -> Self {
        Self {
            consts: HashMap::new(),
            const_tys: HashMap::new(),
            overrides: HashMap::new(),
            constants,
        }
    }

    fn eval_expr(&self, expr: &str, depth: usize) -> IntEval {
        self.eval_expr_scoped(expr, &[], depth)
    }

    fn eval_expr_scoped(
        &self,
        expr: &str,
        scopes: &[HashMap<String, LocalBinding>],
        depth: usize,
    ) -> IntEval {
        self.eval_typed_int_scoped(expr, scopes, depth).into_int_eval()
    }

    fn eval_typed_int_scoped(
        &self,
        expr: &str,
        scopes: &[HashMap<String, LocalBinding>],
        depth: usize,
    ) -> TypedIntEval {
        if depth > 32 {
            return TypedIntEval::NonConst;
        }
        let s = trim_outer_parens(expr.trim());
        if s.is_empty() {
            return TypedIntEval::TypeError("empty expression".to_string());
        }

        if let Some(res) = self.eval_binary_scoped(s, scopes, depth) {
            return res;
        }

        if let Some(rest) = s.strip_prefix('-') {
            return match self.eval_typed_int_scoped(rest, scopes, depth + 1) {
                TypedIntEval::Const(v, kind) => TypedIntEval::Const(-v, kind),
                TypedIntEval::Override { val, kind, .. } => TypedIntEval::Override {
                    val: val.map(|v| -v),
                    kind,
                    single_override: None,
                },
                other => other,
            };
        }

        if let Some(rest) = s.strip_prefix('+') {
            return self.eval_typed_int_scoped(rest, scopes, depth + 1);
        }

        if let Some(rest) = s.strip_prefix('~') {
            return match self.eval_typed_int_scoped(rest, scopes, depth + 1) {
                TypedIntEval::Const(v, kind) => TypedIntEval::Const(bit_not_int(v, kind), kind),
                TypedIntEval::Override { val, kind, .. } => TypedIntEval::Override {
                    val: val.map(|v| bit_not_int(v, kind)),
                    kind,
                    single_override: None,
                },
                other => other,
            };
        }

        if matches!(s, "true" | "false") {
            return TypedIntEval::TypeError(format!("boolean literal `{s}` is not an integer"));
        }

        if is_type_keyword(s) {
            return TypedIntEval::TypeError(format!("type `{s}` is not an integer expression"));
        }

        if let Some(lit) = parse_int_literal(s) {
            let kind = if s.ends_with('u') {
                IntKind::U32
            } else if s.ends_with('i') {
                IntKind::I32
            } else {
                IntKind::Abstract
            };
            return TypedIntEval::Const(lit, kind);
        }

        if looks_like_float_literal(s) {
            return TypedIntEval::TypeError(format!("float literal `{s}` is not an integer"));
        }

        if let Some((callee, args)) = parse_simple_call(s) {
            return self.eval_call_scoped(&callee, &args, scopes, depth + 1);
        }

        if is_plain_ident(s) {
            if let Some(local) = lookup_local_binding(s, scopes) {
                return match local {
                    LocalBinding::LocalConst(scalar) => scalar_to_typed_int_eval(s, scalar),
                    LocalBinding::BufferPtr(_)
                    | LocalBinding::ViewPtr(_)
                    | LocalBinding::Shadowed => TypedIntEval::NonConst,
                };
            }
            if let Some(const_expr) = self.consts.get(s) {
                let evaluated = self.eval_typed_int_scoped(const_expr, &[], depth + 1);
                return coerce_const_typed_int(
                    self.const_tys.get(s).map(String::as_str),
                    evaluated,
                );
            }
            if let Some(ov) = self.overrides.get(s) {
                return self.eval_override(ov, depth + 1);
            }
            return TypedIntEval::NonConst;
        }

        TypedIntEval::NonConst
    }

    fn eval_override(&self, ov: &OverrideDecl, depth: usize) -> TypedIntEval {
        if let Some(ty) = &ov.ty {
            if matches!(ty.as_str(), "f32" | "f16" | "bool") {
                return TypedIntEval::TypeError(format!(
                    "override `{}` has non-integer type `{ty}`",
                    ov.name
                ));
            }
        }

        let mut kind = match ov.ty.as_deref() {
            Some("u32") => IntKind::U32,
            Some("i32") => IntKind::I32,
            _ => IntKind::Abstract,
        };

        let val = if let Some(constants) = self.constants {
            let supplied = ov
                .id
                .and_then(|id| constants.get(&id.to_string()).copied())
                .or_else(|| constants.get(&ov.name).copied());
            if let Some(v) = supplied {
                if !v.is_finite() {
                    return TypedIntEval::TypeError("non-finite override value".to_string());
                }
                if ov.ty.is_none() {
                    if let Some(def) = &ov.default_expr {
                        kind = self.eval_typed_int_scoped(def, &[], depth + 1).int_kind();
                    }
                }
                if ov.ty.as_deref() == Some("u32") && (v < 0.0 || v > u32::MAX as f64) {
                    return TypedIntEval::Override {
                        val: Some(v as i128),
                        kind: IntKind::U32,
                        single_override: Some(ov.name.clone()),
                    };
                }
                Some(v as i128)
            } else if let Some(def) = &ov.default_expr {
                match self.eval_typed_int_scoped(def, &[], depth + 1) {
                    TypedIntEval::Const(v, k) => {
                        if ov.ty.is_none() {
                            kind = k;
                        }
                        Some(v)
                    }
                    TypedIntEval::Override { val, kind: k, .. } => {
                        if ov.ty.is_none() {
                            kind = k;
                        }
                        val
                    }
                    TypedIntEval::TypeError(e) => return TypedIntEval::TypeError(e),
                    TypedIntEval::NonConst => None,
                }
            } else {
                None
            }
        } else {
            None
        };

        TypedIntEval::Override {
            val,
            kind,
            single_override: Some(ov.name.clone()),
        }
    }

    fn eval_call_scoped(
        &self,
        callee: &str,
        args: &[String],
        scopes: &[HashMap<String, LocalBinding>],
        depth: usize,
    ) -> TypedIntEval {
        match callee {
            "u32" if args.is_empty() => TypedIntEval::Const(0, IntKind::U32),
            "i32" if args.is_empty() => TypedIntEval::Const(0, IntKind::I32),
            "u32" if args.len() == 1 => self.eval_int_conv_scoped(&args[0], true, scopes, depth),
            "i32" if args.len() == 1 => self.eval_int_conv_scoped(&args[0], false, scopes, depth),
            "abs" if args.len() == 1 => match self.eval_typed_int_scoped(&args[0], scopes, depth) {
                TypedIntEval::Const(v, kind) => TypedIntEval::Const(v.abs(), kind),
                TypedIntEval::Override { val, kind, .. } => TypedIntEval::Override {
                    val: val.map(|v| v.abs()),
                    kind,
                    single_override: None,
                },
                other => other,
            },
            "min" | "max" if args.len() == 2 => {
                let a = self.eval_typed_int_scoped(&args[0], scopes, depth);
                let b = self.eval_typed_int_scoped(&args[1], scopes, depth);
                let op = |x: i128, y: i128| if callee == "min" { x.min(y) } else { x.max(y) };
                combine_typed_evals(a, b, op)
            }
            "clamp" if args.len() == 3 => {
                let x = self.eval_typed_int_scoped(&args[0], scopes, depth);
                let lo = self.eval_typed_int_scoped(&args[1], scopes, depth);
                let hi = self.eval_typed_int_scoped(&args[2], scopes, depth);
                let ab = combine_typed_evals(x, lo, |a, b| a.max(b));
                combine_typed_evals(ab, hi, |a, b| a.min(b))
            }
            "select" if args.len() == 3 => {
                let f_val = self.eval_typed_int_scoped(&args[0], scopes, depth);
                let t_val = self.eval_typed_int_scoped(&args[1], scopes, depth);
                match self.eval_scalar_scoped(&args[2], scopes, depth) {
                    ConvScalar::Bool(cond) => match (&f_val, &t_val) {
                        (TypedIntEval::TypeError(e), _) | (_, TypedIntEval::TypeError(e)) => {
                            TypedIntEval::TypeError(e.clone())
                        }
                        _ => {
                            if cond {
                                t_val
                            } else {
                                f_val
                            }
                        }
                    },
                    ConvScalar::Override(cond_opt) => match (f_val, t_val) {
                        (TypedIntEval::TypeError(e), _) | (_, TypedIntEval::TypeError(e)) => {
                            TypedIntEval::TypeError(e)
                        }
                        (TypedIntEval::NonConst, _) | (_, TypedIntEval::NonConst) => {
                            TypedIntEval::NonConst
                        }
                        (f_v, t_v) => {
                            let kind = combine_int_kinds(f_v.int_kind(), t_v.int_kind());
                            let chosen = cond_opt.and_then(|c| {
                                let branch = if c != 0.0 { &t_v } else { &f_v };
                                match branch {
                                    TypedIntEval::Const(v, _) => Some(*v),
                                    TypedIntEval::Override { val, .. } => *val,
                                    _ => None,
                                }
                            });
                            TypedIntEval::Override {
                                val: chosen,
                                kind,
                                single_override: None,
                            }
                        }
                    },
                    ConvScalar::NonConst => TypedIntEval::NonConst,
                    ConvScalar::TypeError(e) => TypedIntEval::TypeError(e),
                    _ => TypedIntEval::TypeError("`select` condition must be boolean".to_string()),
                }
            }
            "f32" | "f16" | "bool" => {
                TypedIntEval::TypeError(format!("non-integer constructor `{callee}`"))
            }
            c if c.starts_with("vec") || c.starts_with("mat") => {
                TypedIntEval::TypeError(format!("non-scalar constructor `{c}`"))
            }
            _ => TypedIntEval::NonConst,
        }
    }

    fn eval_binary_scoped(
        &self,
        s: &str,
        scopes: &[HashMap<String, LocalBinding>],
        depth: usize,
    ) -> Option<TypedIntEval> {
        let levels: &[&[&str]] = &[
            &["|"],
            &["^"],
            &["&"],
            &["<<", ">>"],
            &["+", "-"],
            &["*", "/", "%"],
        ];

        for ops in levels {
            if let Some((pos, op)) = find_lowest_precedence_binop(s, ops) {
                let lhs_str = s[..pos].trim();
                let rhs_str = s[pos + op.len()..].trim();
                if lhs_str.is_empty() || rhs_str.is_empty() {
                    continue;
                }
                let lhs = self.eval_typed_int_scoped(lhs_str, scopes, depth + 1);
                let rhs = self.eval_typed_int_scoped(rhs_str, scopes, depth + 1);
                return Some(apply_typed_binop(lhs, rhs, op));
            }
        }
        None
    }

    fn eval_int_conv_scoped(
        &self,
        arg: &str,
        to_u32: bool,
        scopes: &[HashMap<String, LocalBinding>],
        depth: usize,
    ) -> TypedIntEval {
        let target = if to_u32 { "u32" } else { "i32" };
        let kind = if to_u32 { IntKind::U32 } else { IntKind::I32 };
        match self.eval_scalar_scoped(arg, scopes, depth) {
            ConvScalar::Bool(b) => TypedIntEval::Const(if b { 1 } else { 0 }, kind),
            ConvScalar::AbstractInt(v) => {
                let in_range = if to_u32 {
                    v >= 0 && v <= u32::MAX as i128
                } else {
                    v >= i32::MIN as i128 && v <= i32::MAX as i128
                };
                if in_range {
                    TypedIntEval::Const(v, kind)
                } else {
                    TypedIntEval::TypeError(format!(
                        "abstract integer `{v}` out of range for `{target}`"
                    ))
                }
            }
            ConvScalar::ConcreteI32(v) => {
                if v < i32::MIN as i128 || v > i32::MAX as i128 {
                    return TypedIntEval::TypeError(format!("i32 literal `{v}` out of range"));
                }
                if to_u32 {
                    TypedIntEval::Const((v as i32) as u32 as i128, kind)
                } else {
                    TypedIntEval::Const(v, kind)
                }
            }
            ConvScalar::ConcreteU32(v) => {
                if v < 0 || v > u32::MAX as i128 {
                    return TypedIntEval::TypeError(format!("u32 literal `{v}` out of range"));
                }
                if to_u32 {
                    TypedIntEval::Const(v, kind)
                } else {
                    TypedIntEval::Const((v as u32) as i32 as i128, kind)
                }
            }
            ConvScalar::Float(f) => {
                if !f.is_finite() {
                    return TypedIntEval::TypeError(format!(
                        "non-finite float cannot convert to `{target}`"
                    ));
                }
                let t = f.trunc();
                let in_range = if to_u32 {
                    t >= 0.0 && t <= u32::MAX as f64
                } else {
                    t >= i32::MIN as f64 && t <= i32::MAX as f64
                };
                if in_range {
                    TypedIntEval::Const(t as i128, kind)
                } else {
                    TypedIntEval::TypeError(format!("float `{f}` out of range for `{target}`"))
                }
            }
            ConvScalar::Override(val) => {
                if let Some(f) = val {
                    if !f.is_finite() {
                        return TypedIntEval::TypeError(format!(
                            "non-finite override value cannot convert to `{target}`"
                        ));
                    }
                    let t = f.trunc();
                    let in_range = if to_u32 {
                        t >= 0.0 && t <= u32::MAX as f64
                    } else {
                        t >= i32::MIN as f64 && t <= i32::MAX as f64
                    };
                    if !in_range && self.constants.is_some() {
                        return TypedIntEval::TypeError(format!(
                            "override value `{f}` out of range for `{target}`"
                        ));
                    }
                    TypedIntEval::Override {
                        val: if in_range { Some(t as i128) } else { None },
                        kind,
                        single_override: None,
                    }
                } else {
                    TypedIntEval::Override {
                        val: None,
                        kind,
                        single_override: None,
                    }
                }
            }
            ConvScalar::NonConst => TypedIntEval::NonConst,
            ConvScalar::TypeError(e) => TypedIntEval::TypeError(e),
        }
    }

    fn eval_scalar(&self, expr: &str, depth: usize) -> ConvScalar {
        self.eval_scalar_scoped(expr, &[], depth)
    }

    fn eval_scalar_scoped(
        &self,
        expr: &str,
        scopes: &[HashMap<String, LocalBinding>],
        depth: usize,
    ) -> ConvScalar {
        if depth > 32 {
            return ConvScalar::NonConst;
        }
        let s = trim_outer_parens(expr.trim());
        if s.is_empty() {
            return ConvScalar::TypeError("empty expression".to_string());
        }

        if let Some(res) = self.eval_scalar_binary_scoped(s, scopes, depth) {
            return res;
        }

        if let Some(rest) = s.strip_prefix('-') {
            return match self.eval_scalar_scoped(rest, scopes, depth + 1) {
                ConvScalar::AbstractInt(v) => ConvScalar::AbstractInt(-v),
                ConvScalar::ConcreteI32(v) => ConvScalar::ConcreteI32(-v),
                ConvScalar::ConcreteU32(_) => {
                    ConvScalar::TypeError("cannot negate unsigned integer".to_string())
                }
                ConvScalar::Float(f) => ConvScalar::Float(-f),
                ConvScalar::Bool(_) => ConvScalar::TypeError("cannot negate boolean".to_string()),
                ConvScalar::Override(v) => ConvScalar::Override(v.map(|x| -x)),
                other => other,
            };
        }

        if let Some(rest) = s.strip_prefix('+') {
            return match self.eval_scalar_scoped(rest, scopes, depth + 1) {
                ConvScalar::Bool(_) => {
                    ConvScalar::TypeError("unary `+` is not valid on boolean".to_string())
                }
                other => other,
            };
        }

        if let Some(rest) = s.strip_prefix('!') {
            return match self.eval_scalar_scoped(rest, scopes, depth + 1) {
                ConvScalar::Bool(b) => ConvScalar::Bool(!b),
                ConvScalar::Override(v) => {
                    ConvScalar::Override(v.map(|x| if x == 0.0 { 1.0 } else { 0.0 }))
                }
                ConvScalar::NonConst => ConvScalar::NonConst,
                ConvScalar::TypeError(e) => ConvScalar::TypeError(e),
                _ => ConvScalar::TypeError("logical `!` requires boolean operand".to_string()),
            };
        }

        if let Some(rest) = s.strip_prefix('~') {
            return match self.eval_scalar_scoped(rest, scopes, depth + 1) {
                ConvScalar::AbstractInt(v) => ConvScalar::AbstractInt(!v),
                ConvScalar::ConcreteI32(v) => ConvScalar::ConcreteI32((!(v as i32)) as i128),
                ConvScalar::ConcreteU32(v) => ConvScalar::ConcreteU32((!(v as u32)) as i128),
                ConvScalar::NonConst => ConvScalar::NonConst,
                ConvScalar::TypeError(e) => ConvScalar::TypeError(e),
                _ => ConvScalar::TypeError("bitwise `~` requires integer operand".to_string()),
            };
        }

        if s == "true" {
            return ConvScalar::Bool(true);
        }
        if s == "false" {
            return ConvScalar::Bool(false);
        }

        if is_type_keyword(s) {
            return ConvScalar::TypeError(format!("type `{s}` is not a scalar value"));
        }

        if let Some(lit) = parse_int_literal(s) {
            if s.ends_with('u') {
                return ConvScalar::ConcreteU32(lit);
            }
            if s.ends_with('i') {
                return ConvScalar::ConcreteI32(lit);
            }
            return ConvScalar::AbstractInt(lit);
        }

        if looks_like_float_literal(s) {
            return match parse_float_literal(s) {
                Some(f) if f.is_finite() => ConvScalar::Float(f),
                _ => ConvScalar::TypeError(format!("invalid or non-finite float literal `{s}`")),
            };
        }

        if let Some((callee, args)) = parse_simple_call(s) {
            return self.eval_scalar_call_scoped(&callee, &args, scopes, depth + 1);
        }

        if is_plain_ident(s) {
            if let Some(local) = lookup_local_binding(s, scopes) {
                return match local {
                    LocalBinding::LocalConst(scalar) => scalar.clone(),
                    LocalBinding::BufferPtr(_)
                    | LocalBinding::ViewPtr(_)
                    | LocalBinding::Shadowed => ConvScalar::NonConst,
                };
            }
            if let Some(const_expr) = self.consts.get(s) {
                let evaluated = self.eval_scalar_scoped(const_expr, &[], depth + 1);
                return coerce_const_scalar(self.const_tys.get(s).map(String::as_str), evaluated);
            }
            if let Some(ov) = self.overrides.get(s) {
                return self.eval_scalar_override(ov, depth + 1);
            }
            return ConvScalar::NonConst;
        }

        ConvScalar::NonConst
    }

    fn eval_scalar_override(&self, ov: &OverrideDecl, depth: usize) -> ConvScalar {
        let val = if let Some(constants) = self.constants {
            let supplied = ov
                .id
                .and_then(|id| constants.get(&id.to_string()).copied())
                .or_else(|| constants.get(&ov.name).copied());
            if let Some(v) = supplied {
                if !v.is_finite() {
                    return ConvScalar::TypeError("non-finite override value".to_string());
                }
                Some(v)
            } else if let Some(def) = &ov.default_expr {
                match self.eval_scalar(def, depth + 1) {
                    ConvScalar::AbstractInt(v)
                    | ConvScalar::ConcreteI32(v)
                    | ConvScalar::ConcreteU32(v) => Some(v as f64),
                    ConvScalar::Float(f) => Some(f),
                    ConvScalar::Bool(b) => Some(if b { 1.0 } else { 0.0 }),
                    ConvScalar::Override(v) => v,
                    ConvScalar::TypeError(e) => return ConvScalar::TypeError(e),
                    ConvScalar::NonConst => None,
                }
            } else {
                None
            }
        } else {
            None
        };

        ConvScalar::Override(val)
    }

    fn eval_scalar_call_scoped(
        &self,
        callee: &str,
        args: &[String],
        scopes: &[HashMap<String, LocalBinding>],
        depth: usize,
    ) -> ConvScalar {
        match callee {
            "u32" if args.is_empty() => ConvScalar::ConcreteU32(0),
            "i32" if args.is_empty() => ConvScalar::ConcreteI32(0),
            "f32" | "f16" if args.is_empty() => ConvScalar::Float(0.0),
            "bool" if args.is_empty() => ConvScalar::Bool(false),
            "u32" if args.len() == 1 => {
                match self.eval_int_conv_scoped(&args[0], true, scopes, depth) {
                    TypedIntEval::Const(v, _) => ConvScalar::ConcreteU32(v),
                    TypedIntEval::Override { val, .. } => {
                        ConvScalar::Override(val.map(|v| v as f64))
                    }
                    TypedIntEval::NonConst => ConvScalar::NonConst,
                    TypedIntEval::TypeError(e) => ConvScalar::TypeError(e),
                }
            }
            "i32" if args.len() == 1 => {
                match self.eval_int_conv_scoped(&args[0], false, scopes, depth) {
                    TypedIntEval::Const(v, _) => ConvScalar::ConcreteI32(v),
                    TypedIntEval::Override { val, .. } => {
                        ConvScalar::Override(val.map(|v| v as f64))
                    }
                    TypedIntEval::NonConst => ConvScalar::NonConst,
                    TypedIntEval::TypeError(e) => ConvScalar::TypeError(e),
                }
            }
            "f32" | "f16" if args.len() == 1 => match self.eval_scalar_scoped(&args[0], scopes, depth) {
                ConvScalar::Bool(b) => ConvScalar::Float(if b { 1.0 } else { 0.0 }),
                ConvScalar::AbstractInt(v)
                | ConvScalar::ConcreteI32(v)
                | ConvScalar::ConcreteU32(v) => ConvScalar::Float(v as f64),
                ConvScalar::Float(f) => {
                    let ok = if callee == "f32" {
                        (f as f32).is_finite()
                    } else {
                        f.is_finite() && f.abs() <= 65504.0
                    };
                    if ok {
                        ConvScalar::Float(f)
                    } else {
                        ConvScalar::TypeError(format!("float `{f}` out of range for `{callee}`"))
                    }
                }
                ConvScalar::Override(v) => ConvScalar::Override(v),
                ConvScalar::NonConst => ConvScalar::NonConst,
                ConvScalar::TypeError(e) => ConvScalar::TypeError(e),
            },
            "bool" if args.len() == 1 => match self.eval_scalar_scoped(&args[0], scopes, depth) {
                ConvScalar::Bool(b) => ConvScalar::Bool(b),
                ConvScalar::AbstractInt(v)
                | ConvScalar::ConcreteI32(v)
                | ConvScalar::ConcreteU32(v) => ConvScalar::Bool(v != 0),
                ConvScalar::Float(f) => ConvScalar::Bool(f != 0.0),
                ConvScalar::Override(v) => {
                    ConvScalar::Override(v.map(|x| if x != 0.0 { 1.0 } else { 0.0 }))
                }
                ConvScalar::NonConst => ConvScalar::NonConst,
                ConvScalar::TypeError(e) => ConvScalar::TypeError(e),
            },
            "abs" if args.len() == 1 => match self.eval_scalar_scoped(&args[0], scopes, depth) {
                ConvScalar::AbstractInt(v) => ConvScalar::AbstractInt(v.abs()),
                ConvScalar::ConcreteI32(v) => ConvScalar::ConcreteI32(v.abs()),
                ConvScalar::ConcreteU32(v) => ConvScalar::ConcreteU32(v),
                ConvScalar::Float(f) => ConvScalar::Float(f.abs()),
                ConvScalar::Override(v) => ConvScalar::Override(v.map(f64::abs)),
                ConvScalar::NonConst => ConvScalar::NonConst,
                ConvScalar::TypeError(e) => ConvScalar::TypeError(e),
                ConvScalar::Bool(_) => {
                    ConvScalar::TypeError("`abs` does not accept boolean".to_string())
                }
            },
            "min" | "max" if args.len() == 2 => {
                let a = self.eval_scalar_scoped(&args[0], scopes, depth);
                let b = self.eval_scalar_scoped(&args[1], scopes, depth);
                combine_scalar_minmax(a, b, callee == "min")
            }
            "clamp" if args.len() == 3 => {
                let x = self.eval_scalar_scoped(&args[0], scopes, depth);
                let lo = self.eval_scalar_scoped(&args[1], scopes, depth);
                let hi = self.eval_scalar_scoped(&args[2], scopes, depth);
                let clamped_lo = combine_scalar_minmax(x, lo, false);
                combine_scalar_minmax(clamped_lo, hi, true)
            }
            "select" if args.len() == 3 => {
                let f_val = self.eval_scalar_scoped(&args[0], scopes, depth);
                let t_val = self.eval_scalar_scoped(&args[1], scopes, depth);
                match self.eval_scalar_scoped(&args[2], scopes, depth) {
                    ConvScalar::Bool(cond) => match (&f_val, &t_val) {
                        (ConvScalar::TypeError(e), _) | (_, ConvScalar::TypeError(e)) => {
                            ConvScalar::TypeError(e.clone())
                        }
                        _ => {
                            if cond {
                                t_val
                            } else {
                                f_val
                            }
                        }
                    },
                    ConvScalar::Override(cond_opt) => match (&f_val, &t_val) {
                        (ConvScalar::TypeError(e), _) | (_, ConvScalar::TypeError(e)) => {
                            ConvScalar::TypeError(e.clone())
                        }
                        (ConvScalar::NonConst, _) | (_, ConvScalar::NonConst) => {
                            ConvScalar::NonConst
                        }
                        _ => {
                            let chosen = cond_opt.and_then(|c| {
                                let branch = if c != 0.0 { &t_val } else { &f_val };
                                scalar_as_f64(branch)
                            });
                            ConvScalar::Override(chosen)
                        }
                    },
                    ConvScalar::NonConst => ConvScalar::NonConst,
                    ConvScalar::TypeError(e) => ConvScalar::TypeError(e),
                    _ => ConvScalar::TypeError("`select` condition must be boolean".to_string()),
                }
            }
            c if c.starts_with("vec") || c.starts_with("mat") => {
                ConvScalar::TypeError(format!("non-scalar constructor `{c}`"))
            }
            _ => ConvScalar::NonConst,
        }
    }

    fn eval_scalar_binary_scoped(
        &self,
        s: &str,
        scopes: &[HashMap<String, LocalBinding>],
        depth: usize,
    ) -> Option<ConvScalar> {
        let levels: &[&[&str]] = &[
            &["||"],
            &["&&"],
            &["==", "!=", "<=", ">=", "<", ">"],
            &["|"],
            &["^"],
            &["&"],
            &["<<", ">>"],
            &["+", "-"],
            &["*", "/", "%"],
        ];

        for ops in levels {
            if let Some((pos, op)) = find_lowest_precedence_binop(s, ops) {
                let lhs_str = s[..pos].trim();
                let rhs_str = s[pos + op.len()..].trim();
                if lhs_str.is_empty() || rhs_str.is_empty() {
                    continue;
                }
                let lhs = self.eval_scalar_scoped(lhs_str, scopes, depth + 1);
                let rhs = self.eval_scalar_scoped(rhs_str, scopes, depth + 1);
                return Some(apply_scalar_binop(lhs, rhs, op));
            }
        }
        None
    }
}

fn lookup_local_binding<'a>(
    name: &str,
    scopes: &'a [HashMap<String, LocalBinding>],
) -> Option<&'a LocalBinding> {
    for scope in scopes.iter().rev() {
        if let Some(binding) = scope.get(name) {
            return Some(binding);
        }
    }
    None
}

fn coerce_const_scalar(ty: Option<&str>, evaluated: ConvScalar) -> ConvScalar {
    match (ty, evaluated) {
        (Some("i32"), ConvScalar::AbstractInt(v)) => ConvScalar::ConcreteI32(v),
        (Some("u32"), ConvScalar::AbstractInt(v)) => ConvScalar::ConcreteU32(v),
        (Some("f32" | "f16"), ConvScalar::AbstractInt(v)) => ConvScalar::Float(v as f64),
        (_, other) => other,
    }
}

fn scalar_to_typed_int_eval(name: &str, scalar: &ConvScalar) -> TypedIntEval {
    match scalar {
        ConvScalar::AbstractInt(v) => TypedIntEval::Const(*v, IntKind::Abstract),
        ConvScalar::ConcreteI32(v) => TypedIntEval::Const(*v, IntKind::I32),
        ConvScalar::ConcreteU32(v) => TypedIntEval::Const(*v, IntKind::U32),
        ConvScalar::Bool(_) => {
            TypedIntEval::TypeError(format!("local const `{name}` is a boolean, not an integer"))
        }
        ConvScalar::Float(_) => {
            TypedIntEval::TypeError(format!("local const `{name}` is a float, not an integer"))
        }
        ConvScalar::TypeError(e) => TypedIntEval::TypeError(e.clone()),
        ConvScalar::NonConst | ConvScalar::Override(_) => TypedIntEval::NonConst,
    }
}

fn scalar_as_f64(s: &ConvScalar) -> Option<f64> {
    match *s {
        ConvScalar::Float(f) => Some(f),
        ConvScalar::AbstractInt(v) | ConvScalar::ConcreteI32(v) | ConvScalar::ConcreteU32(v) => {
            Some(v as f64)
        }
        ConvScalar::Bool(b) => Some(if b { 1.0 } else { 0.0 }),
        ConvScalar::Override(v) => v,
        ConvScalar::NonConst | ConvScalar::TypeError(_) => None,
    }
}

fn combine_scalar_minmax(a: ConvScalar, b: ConvScalar, is_min: bool) -> ConvScalar {
    match (&a, &b) {
        (ConvScalar::TypeError(e), _) | (_, ConvScalar::TypeError(e)) => {
            ConvScalar::TypeError(e.clone())
        }
        (ConvScalar::NonConst, _) | (_, ConvScalar::NonConst) => ConvScalar::NonConst,
        (ConvScalar::Bool(_), _) | (_, ConvScalar::Bool(_)) => {
            ConvScalar::TypeError("`min`/`max` do not accept boolean".to_string())
        }
        (ConvScalar::Override(_), _) | (_, ConvScalar::Override(_)) => {
            let res = scalar_as_f64(&a)
                .zip(scalar_as_f64(&b))
                .map(|(x, y)| if is_min { x.min(y) } else { x.max(y) });
            ConvScalar::Override(res)
        }
        (ConvScalar::Float(_), _) | (_, ConvScalar::Float(_)) => {
            let (Some(x), Some(y)) = (scalar_as_f64(&a), scalar_as_f64(&b)) else {
                return ConvScalar::TypeError("invalid float operands for `min`/`max`".to_string());
            };
            ConvScalar::Float(if is_min { x.min(y) } else { x.max(y) })
        }
        (
            ConvScalar::AbstractInt(x) | ConvScalar::ConcreteI32(x) | ConvScalar::ConcreteU32(x),
            ConvScalar::AbstractInt(y) | ConvScalar::ConcreteI32(y) | ConvScalar::ConcreteU32(y),
        ) => {
            let v = if is_min { (*x).min(*y) } else { (*x).max(*y) };
            if matches!(a, ConvScalar::ConcreteU32(_)) || matches!(b, ConvScalar::ConcreteU32(_)) {
                ConvScalar::ConcreteU32(v)
            } else if matches!(a, ConvScalar::ConcreteI32(_))
                || matches!(b, ConvScalar::ConcreteI32(_))
            {
                ConvScalar::ConcreteI32(v)
            } else {
                ConvScalar::AbstractInt(v)
            }
        }
    }
}

fn apply_scalar_binop(a: ConvScalar, b: ConvScalar, op: &str) -> ConvScalar {
    let as_f64 = |s: &ConvScalar| -> Option<f64> {
        match *s {
            ConvScalar::Float(f) => Some(f),
            ConvScalar::AbstractInt(v)
            | ConvScalar::ConcreteI32(v)
            | ConvScalar::ConcreteU32(v) => Some(v as f64),
            _ => None,
        }
    };

    if matches!(op, "&&" | "||") {
        return match (&a, &b) {
            (ConvScalar::TypeError(e), _) | (_, ConvScalar::TypeError(e)) => {
                ConvScalar::TypeError(e.clone())
            }
            (ConvScalar::NonConst, _) | (_, ConvScalar::NonConst) => ConvScalar::NonConst,
            (ConvScalar::Bool(x), ConvScalar::Bool(y)) => {
                ConvScalar::Bool(if op == "&&" { *x && *y } else { *x || *y })
            }
            (ConvScalar::Override(vx), ConvScalar::Bool(y)) => ConvScalar::Override(vx.map(|x| {
                let bx = x != 0.0;
                let res = if op == "&&" { bx && *y } else { bx || *y };
                if res { 1.0 } else { 0.0 }
            })),
            (ConvScalar::Bool(x), ConvScalar::Override(vy)) => ConvScalar::Override(vy.map(|y| {
                let by = y != 0.0;
                let res = if op == "&&" { *x && by } else { *x || by };
                if res { 1.0 } else { 0.0 }
            })),
            (ConvScalar::Override(vx), ConvScalar::Override(vy)) => {
                ConvScalar::Override(vx.zip(*vy).map(|(x, y)| {
                    let bx = x != 0.0;
                    let by = y != 0.0;
                    let res = if op == "&&" { bx && by } else { bx || by };
                    if res { 1.0 } else { 0.0 }
                }))
            }
            _ => ConvScalar::TypeError(format!("operator `{op}` requires boolean operands")),
        };
    }

    if matches!(op, "==" | "!=" | "<" | "<=" | ">" | ">=") {
        let cmp_f64 = |x: f64, y: f64| -> bool {
            match op {
                "==" => x == y,
                "!=" => x != y,
                "<" => x < y,
                "<=" => x <= y,
                ">" => x > y,
                ">=" => x >= y,
                _ => false,
            }
        };
        let cmp_i128 = |x: i128, y: i128| -> bool {
            match op {
                "==" => x == y,
                "!=" => x != y,
                "<" => x < y,
                "<=" => x <= y,
                ">" => x > y,
                ">=" => x >= y,
                _ => false,
            }
        };
        return match (&a, &b) {
            (ConvScalar::TypeError(e), _) | (_, ConvScalar::TypeError(e)) => {
                ConvScalar::TypeError(e.clone())
            }
            (ConvScalar::NonConst, _) | (_, ConvScalar::NonConst) => ConvScalar::NonConst,
            (ConvScalar::Bool(x), ConvScalar::Bool(y)) => match op {
                "==" => ConvScalar::Bool(x == y),
                "!=" => ConvScalar::Bool(x != y),
                _ => ConvScalar::TypeError(format!("operator `{op}` is not valid on boolean")),
            },
            (ConvScalar::Bool(_), _) | (_, ConvScalar::Bool(_)) => ConvScalar::TypeError(format!(
                "operator `{op}` cannot mix boolean and numeric operands"
            )),
            (ConvScalar::Override(vx), _) | (_, ConvScalar::Override(vx)) => {
                let vy = match (&a, &b) {
                    (ConvScalar::Override(_), ConvScalar::Override(y)) => *y,
                    (ConvScalar::Override(_), other) => as_f64(other),
                    (other, ConvScalar::Override(_)) => as_f64(other),
                    _ => None,
                };
                let res = match (&a, &b) {
                    (ConvScalar::Override(_), _) => {
                        vx.zip(vy).map(|(x, y)| if cmp_f64(x, y) { 1.0 } else { 0.0 })
                    }
                    (_, ConvScalar::Override(_)) => {
                        vy.zip(*vx).map(|(x, y)| if cmp_f64(x, y) { 1.0 } else { 0.0 })
                    }
                    _ => None,
                };
                ConvScalar::Override(res)
            }
            (ConvScalar::Float(_), _) | (_, ConvScalar::Float(_)) => {
                let (Some(x), Some(y)) = (as_f64(&a), as_f64(&b)) else {
                    return ConvScalar::TypeError(format!("invalid float operands for `{op}`"));
                };
                ConvScalar::Bool(cmp_f64(x, y))
            }
            (
                ConvScalar::AbstractInt(x) | ConvScalar::ConcreteI32(x) | ConvScalar::ConcreteU32(x),
                ConvScalar::AbstractInt(y) | ConvScalar::ConcreteI32(y) | ConvScalar::ConcreteU32(y),
            ) => ConvScalar::Bool(cmp_i128(*x, *y)),
        };
    }

    let eval_f64 = |x: f64, y: f64| -> Option<f64> {
        let res = match op {
            "+" => x + y,
            "-" => x - y,
            "*" => x * y,
            "/" => {
                if y == 0.0 {
                    return None;
                }
                x / y
            }
            "%" => {
                if y == 0.0 {
                    return None;
                }
                x % y
            }
            _ => return None,
        };
        res.is_finite().then_some(res)
    };

    match (&a, &b) {
        (ConvScalar::TypeError(e), _) | (_, ConvScalar::TypeError(e)) => {
            ConvScalar::TypeError(e.clone())
        }
        (ConvScalar::NonConst, _) | (_, ConvScalar::NonConst) => ConvScalar::NonConst,
        (ConvScalar::Bool(_), _) | (_, ConvScalar::Bool(_)) => {
            ConvScalar::TypeError(format!("operator `{op}` is not valid on boolean"))
        }
        (ConvScalar::Override(vx), _) | (_, ConvScalar::Override(vx)) => {
            let vy = match (&a, &b) {
                (ConvScalar::Override(_), ConvScalar::Override(y)) => *y,
                (ConvScalar::Override(_), other) => as_f64(other),
                (other, ConvScalar::Override(_)) => as_f64(other),
                _ => None,
            };
            let res = match (&a, &b) {
                (ConvScalar::Override(_), _) => vx.zip(vy).and_then(|(x, y)| eval_f64(x, y)),
                (_, ConvScalar::Override(_)) => vy.zip(*vx).and_then(|(x, y)| eval_f64(x, y)),
                _ => None,
            };
            ConvScalar::Override(res)
        }
        (ConvScalar::Float(_), _) | (_, ConvScalar::Float(_)) => {
            let (Some(x), Some(y)) = (as_f64(&a), as_f64(&b)) else {
                return ConvScalar::TypeError(format!("invalid float operands for `{op}`"));
            };
            match eval_f64(x, y) {
                Some(v) => ConvScalar::Float(v),
                None => ConvScalar::TypeError(format!("invalid float operation `{op}`")),
            }
        }
        (
            ConvScalar::AbstractInt(x) | ConvScalar::ConcreteI32(x) | ConvScalar::ConcreteU32(x),
            ConvScalar::AbstractInt(y) | ConvScalar::ConcreteI32(y) | ConvScalar::ConcreteU32(y),
        ) => {
            let res = apply_typed_binop(
                TypedIntEval::Const(*x, IntKind::Abstract),
                TypedIntEval::Const(*y, IntKind::Abstract),
                op,
            );
            match res {
                TypedIntEval::Const(v, _) => {
                    if matches!(a, ConvScalar::ConcreteU32(_))
                        || matches!(b, ConvScalar::ConcreteU32(_))
                    {
                        ConvScalar::ConcreteU32(v)
                    } else if matches!(a, ConvScalar::ConcreteI32(_))
                        || matches!(b, ConvScalar::ConcreteI32(_))
                    {
                        ConvScalar::ConcreteI32(v)
                    } else {
                        ConvScalar::AbstractInt(v)
                    }
                }
                TypedIntEval::TypeError(e) => ConvScalar::TypeError(e),
                _ => ConvScalar::NonConst,
            }
        }
    }
}

fn combine_typed_evals(
    a: TypedIntEval,
    b: TypedIntEval,
    op: impl FnOnce(i128, i128) -> i128,
) -> TypedIntEval {
    match (a, b) {
        (TypedIntEval::TypeError(e), _) | (_, TypedIntEval::TypeError(e)) => {
            TypedIntEval::TypeError(e)
        }
        (TypedIntEval::NonConst, _) | (_, TypedIntEval::NonConst) => TypedIntEval::NonConst,
        (TypedIntEval::Const(x, kx), TypedIntEval::Const(y, ky)) => {
            TypedIntEval::Const(op(x, y), combine_int_kinds(kx, ky))
        }
        (TypedIntEval::Const(x, kx), TypedIntEval::Override { val, kind: ky, .. }) => {
            TypedIntEval::Override {
                val: val.map(|y| op(x, y)),
                kind: combine_int_kinds(kx, ky),
                single_override: None,
            }
        }
        (TypedIntEval::Override { val, kind: kx, .. }, TypedIntEval::Const(y, ky)) => {
            TypedIntEval::Override {
                val: val.map(|x| op(x, y)),
                kind: combine_int_kinds(kx, ky),
                single_override: None,
            }
        }
        (
            TypedIntEval::Override {
                val: vx, kind: kx, ..
            },
            TypedIntEval::Override {
                val: vy, kind: ky, ..
            },
        ) => TypedIntEval::Override {
            val: vx.zip(vy).map(|(x, y)| op(x, y)),
            kind: combine_int_kinds(kx, ky),
            single_override: None,
        },
    }
}

fn apply_typed_binop(a: TypedIntEval, b: TypedIntEval, op: &str) -> TypedIntEval {
    let checked = |x: i128, y: i128| -> Option<i128> {
        match op {
            "+" => x.checked_add(y),
            "-" => x.checked_sub(y),
            "*" => x.checked_mul(y),
            "/" => {
                if y == 0 {
                    None
                } else {
                    x.checked_div(y)
                }
            }
            "%" => {
                if y == 0 {
                    None
                } else {
                    x.checked_rem(y)
                }
            }
            "&" => Some(x & y),
            "|" => Some(x | y),
            "^" => Some(x ^ y),
            "<<" => u32::try_from(y).ok().and_then(|s| x.checked_shl(s)),
            ">>" => u32::try_from(y).ok().and_then(|s| x.checked_shr(s)),
            _ => None,
        }
    };

    match (a, b) {
        (TypedIntEval::TypeError(e), _) | (_, TypedIntEval::TypeError(e)) => {
            TypedIntEval::TypeError(e)
        }
        (TypedIntEval::NonConst, _) | (_, TypedIntEval::NonConst) => TypedIntEval::NonConst,
        (TypedIntEval::Const(x, kx), TypedIntEval::Const(y, ky)) => match checked(x, y) {
            Some(v) => TypedIntEval::Const(v, combine_int_kinds(kx, ky)),
            None => TypedIntEval::TypeError("integer overflow or division by zero".to_string()),
        },
        (TypedIntEval::Const(x, kx), TypedIntEval::Override { val, kind: ky, .. }) => {
            TypedIntEval::Override {
                val: val.and_then(|y| checked(x, y)),
                kind: combine_int_kinds(kx, ky),
                single_override: None,
            }
        }
        (TypedIntEval::Override { val, kind: kx, .. }, TypedIntEval::Const(y, ky)) => {
            TypedIntEval::Override {
                val: val.and_then(|x| checked(x, y)),
                kind: combine_int_kinds(kx, ky),
                single_override: None,
            }
        }
        (
            TypedIntEval::Override {
                val: vx, kind: kx, ..
            },
            TypedIntEval::Override {
                val: vy, kind: ky, ..
            },
        ) => TypedIntEval::Override {
            val: vx.zip(vy).and_then(|(x, y)| checked(x, y)),
            kind: combine_int_kinds(kx, ky),
            single_override: None,
        },
    }
}

fn prev_ident_before(s: &str, idx: usize) -> Option<&str> {
    let prev = s[..idx].trim_end();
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

fn is_const_template_callee(name: &str) -> bool {
    matches!(
        name,
        "bitcast"
            | "vec2"
            | "vec3"
            | "vec4"
            | "array"
            | "mat2x2"
            | "mat2x3"
            | "mat2x4"
            | "mat3x2"
            | "mat3x3"
            | "mat3x4"
            | "mat4x2"
            | "mat4x3"
            | "mat4x4"
    )
}

fn find_lowest_precedence_binop<'a>(s: &str, ops: &[&'a str]) -> Option<(usize, &'a str)> {
    let bytes = s.as_bytes();
    let mut depth = 0i32;
    let mut found: Option<(usize, &'a str)> = None;
    let mut i = 0usize;
    while i < bytes.len() {
        if bytes[i] >= 0x80 {
            i = next_char_pos(s, i);
            continue;
        }
        match bytes[i] {
            b'(' | b'[' | b'{' => depth += 1,
            b')' | b']' | b'}' => depth -= 1,
            _ if depth == 0 => {
                if bytes[i] == b'<'
                    && prev_ident_before(s, i).is_some_and(is_const_template_callee)
                {
                    if let Some(gt) = find_matching_angle(s, i) {
                        i = gt + 1;
                        continue;
                    }
                }
                for &op in ops {
                    if !bytes[i..].starts_with(op.as_bytes()) {
                        continue;
                    }
                    if op == "|"
                        && (bytes[i..].starts_with(b"||") || (i > 0 && bytes[i - 1] == b'|'))
                    {
                        continue;
                    }
                    if op == "&"
                        && (bytes[i..].starts_with(b"&&") || (i > 0 && bytes[i - 1] == b'&'))
                    {
                        continue;
                    }
                    if op == "<"
                        && (bytes[i..].starts_with(b"<=")
                            || bytes[i..].starts_with(b"<<")
                            || (i > 0 && bytes[i - 1] == b'<'))
                    {
                        continue;
                    }
                    if op == ">"
                        && (bytes[i..].starts_with(b">=")
                            || bytes[i..].starts_with(b">>")
                            || (i > 0 && matches!(bytes[i - 1], b'>' | b'-')))
                    {
                        continue;
                    }
                    if matches!(op, "+" | "-") {
                        if is_float_exponent_sign(s, i) {
                            continue;
                        }
                        let prev = s[..i].trim_end();
                        if prev.is_empty()
                            || prev.ends_with(|c: char| {
                                matches!(
                                    c,
                                    '+' | '-'
                                        | '*'
                                        | '/'
                                        | '%'
                                        | '('
                                        | '['
                                        | ','
                                        | '&'
                                        | '|'
                                        | '^'
                                        | '<'
                                        | '>'
                                        | '~'
                                        | '!'
                                        | '='
                                )
                            })
                        {
                            continue;
                        }
                    }
                    found = Some((i, op));
                    i += op.len() - 1;
                    break;
                }
            }
            _ => {}
        }
        i += 1;
    }
    found
}

fn parse_int_literal(s: &str) -> Option<i128> {
    let trimmed = s.trim();
    let core = trimmed
        .strip_suffix('u')
        .or_else(|| trimmed.strip_suffix('i'))
        .unwrap_or(trimmed);
    if core.is_empty() {
        return None;
    }
    if let Some(hex) = core.strip_prefix("0x").or_else(|| core.strip_prefix("0X")) {
        if !hex.is_empty() && hex.bytes().all(|b| b.is_ascii_hexdigit()) {
            return i128::from_str_radix(hex, 16).ok();
        }
        return None;
    }
    if core.bytes().all(|b| b.is_ascii_digit()) {
        return core.parse::<i128>().ok();
    }
    None
}

fn is_float_exponent_sign(s: &str, pos: usize) -> bool {
    let bytes = s.as_bytes();
    if pos < 2 || !matches!(bytes[pos - 1], b'e' | b'E' | b'p' | b'P') {
        return false;
    }
    let mut start = pos - 1;
    while start > 0 && (is_ident_char(bytes[start - 1]) || bytes[start - 1] == b'.') {
        start -= 1;
    }
    let first = bytes[start];
    first.is_ascii_digit() || first == b'.'
}

fn parse_float_literal(s: &str) -> Option<f64> {
    let trimmed = s.trim();
    if trimmed.is_empty() {
        return None;
    }

    if let Some(hex) = trimmed.strip_prefix("0x").or_else(|| trimmed.strip_prefix("0X")) {
        let hex = hex
            .strip_suffix('f')
            .or_else(|| hex.strip_suffix('h'))
            .unwrap_or(hex);
        let p_pos = hex.find(|c| c == 'p' || c == 'P')?;
        let mant_str = &hex[..p_pos];
        let exp: i32 = hex[p_pos + 1..].parse().ok()?;
        let (int_part, frac_part) = mant_str.split_once('.').unwrap_or((mant_str, ""));
        if int_part.is_empty() && frac_part.is_empty() {
            return None;
        }
        let mut val = 0.0f64;
        for ch in int_part.chars() {
            val = val * 16.0 + (ch.to_digit(16)? as f64);
        }
        let mut frac_scale = 1.0f64 / 16.0;
        for ch in frac_part.chars() {
            val += (ch.to_digit(16)? as f64) * frac_scale;
            frac_scale /= 16.0;
        }
        return Some(val * 2.0f64.powi(exp));
    }

    let core = trimmed
        .strip_suffix('f')
        .or_else(|| trimmed.strip_suffix('h'))
        .unwrap_or(trimmed);
    if core.is_empty() || !(core.as_bytes()[0].is_ascii_digit() || core.as_bytes()[0] == b'.') {
        return None;
    }
    core.parse::<f64>().ok()
}

fn looks_like_float_literal(s: &str) -> bool {
    let trimmed = s.trim();
    if trimmed.is_empty() {
        return false;
    }
    let first = trimmed.as_bytes()[0];
    if !(first.is_ascii_digit() || first == b'.') {
        return false;
    }
    trimmed.contains('.')
        || trimmed.ends_with('f')
        || trimmed.ends_with('h')
        || trimmed.contains('e')
        || trimmed.contains('E')
        || trimmed.contains('p')
        || trimmed.contains('P')
}

fn is_type_keyword(s: &str) -> bool {
    matches!(
        s,
        "u32"
            | "i32"
            | "f32"
            | "f16"
            | "bool"
            | "vec2i"
            | "vec2u"
            | "vec2f"
            | "vec2h"
            | "vec3i"
            | "vec3u"
            | "vec3f"
            | "vec3h"
            | "vec4i"
            | "vec4u"
            | "vec4f"
            | "vec4h"
            | "mat2x2f"
            | "mat2x3f"
            | "mat2x4f"
            | "mat3x2f"
            | "mat3x3f"
            | "mat3x4f"
            | "mat4x2f"
            | "mat4x3f"
            | "mat4x4f"
            | "mat2x2h"
            | "mat2x3h"
            | "mat2x4h"
            | "mat3x2h"
            | "mat3x3h"
            | "mat3x4h"
            | "mat4x2h"
            | "mat4x3h"
            | "mat4x4h"
            | "sampler"
            | "sampler_comparison"
            | "texture_external"
    )
}

fn parse_simple_call(s: &str) -> Option<(String, Vec<String>)> {
    let open = s.find('(')?;
    let callee = s[..open].trim();
    if callee.is_empty()
        || !callee
            .chars()
            .all(|c| is_ident_continue_char(c) || c == '<' || c == '>')
    {
        return None;
    }
    let close = find_matching_delimiter(s, open, b'(', b')')?;
    if !s[close + 1..].trim().is_empty() {
        return None;
    }
    let inner = s[open + 1..close].trim();
    let args = if inner.is_empty() {
        Vec::new()
    } else {
        split_top_level_args(inner)
            .into_iter()
            .filter(|a| !a.is_empty())
            .collect()
    };
    Some((callee.to_string(), args))
}

struct TypeEnv<'a> {
    f16_enabled: bool,
    eval: ConstEvalEnv<'a>,
    aliases: HashMap<String, String>,
    raw_structs: HashMap<String, Vec<(Option<String>, Option<String>, String, String)>>,
    structs: HashMap<String, StructInfo>,
}

impl<'a> TypeEnv<'a> {
    fn new(f16_enabled: bool, constants: Option<&'a HashMap<String, f64>>) -> Self {
        Self {
            f16_enabled,
            eval: ConstEvalEnv::new(constants),
            aliases: HashMap::new(),
            raw_structs: HashMap::new(),
            structs: HashMap::new(),
        }
    }

    fn resolve_type(&mut self, ty_str: &str, depth: usize) -> Result<ResolvedType, String> {
        if depth > 24 {
            return Err("cyclic type alias".to_string());
        }
        let s = ty_str.trim();
        if s.is_empty() {
            return Err("empty type".to_string());
        }

        if s == "buffer" {
            return Ok(ResolvedType::Buffer(BufferSpec::Unsized));
        }

        if let Some(rest) = s.strip_prefix("buffer") {
            let rest_trimmed = rest.trim_start();
            if rest_trimmed.starts_with('<') {
                return self.parse_sized_buffer_type(rest_trimmed);
            }
        }

        match s {
            "u32" => return Ok(ResolvedType::Scalar(ScalarTy::U32)),
            "i32" => return Ok(ResolvedType::Scalar(ScalarTy::I32)),
            "f32" => return Ok(ResolvedType::Scalar(ScalarTy::F32)),
            "f16" => return Ok(ResolvedType::Scalar(ScalarTy::F16)),
            "bool" => return Ok(ResolvedType::Scalar(ScalarTy::Bool)),
            "vec2u" => return Ok(ResolvedType::Vector(2, ScalarTy::U32)),
            "vec2i" => return Ok(ResolvedType::Vector(2, ScalarTy::I32)),
            "vec2f" => return Ok(ResolvedType::Vector(2, ScalarTy::F32)),
            "vec2h" => return Ok(ResolvedType::Vector(2, ScalarTy::F16)),
            "vec3u" => return Ok(ResolvedType::Vector(3, ScalarTy::U32)),
            "vec3i" => return Ok(ResolvedType::Vector(3, ScalarTy::I32)),
            "vec3f" => return Ok(ResolvedType::Vector(3, ScalarTy::F32)),
            "vec3h" => return Ok(ResolvedType::Vector(3, ScalarTy::F16)),
            "vec4u" => return Ok(ResolvedType::Vector(4, ScalarTy::U32)),
            "vec4i" => return Ok(ResolvedType::Vector(4, ScalarTy::I32)),
            "vec4f" => return Ok(ResolvedType::Vector(4, ScalarTy::F32)),
            "vec4h" => return Ok(ResolvedType::Vector(4, ScalarTy::F16)),
            _ => {}
        }

        if let Some((c, r, sc)) = parse_matrix_alias(s) {
            return Ok(ResolvedType::Matrix(c, r, sc));
        }

        if let Some((base, args)) = parse_template_type(s)? {
            match base {
                "ptr" => {
                    if args.len() < 2 || args.len() > 3 {
                        return Err(format!("invalid ptr template arguments in `{s}`"));
                    }
                    let space = parse_addr_space(&args[0])
                        .ok_or_else(|| format!("invalid address space `{}`", args[0]))?;
                    let pointee = self.resolve_type(&args[1], depth + 1)?;
                    let explicit_access = if args.len() == 3 {
                        let am = parse_access_mode(&args[2])
                            .ok_or_else(|| format!("invalid access mode `{}`", args[2]))?;
                        Some(am)
                    } else {
                        None
                    };
                    let access = access_mode_allowed_for_ptr(space, explicit_access)
                        .ok_or_else(|| format!("invalid access mode for `{s}`"))?;
                    return Ok(ResolvedType::Ptr {
                        space,
                        pointee: Box::new(pointee),
                        access,
                    });
                }
                "vec2" | "vec3" | "vec4" if args.len() == 1 => {
                    let n = base.as_bytes()[3] as u32 - b'0' as u32;
                    let elem = self.resolve_type(&args[0], depth + 1)?;
                    if let ResolvedType::Scalar(sc) = elem {
                        return Ok(ResolvedType::Vector(n, sc));
                    }
                    return Err(format!("invalid vector element type `{}`", args[0]));
                }
                "mat2x2" | "mat2x3" | "mat2x4" | "mat3x2" | "mat3x3" | "mat3x4" | "mat4x2"
                | "mat4x3" | "mat4x4"
                    if args.len() == 1 =>
                {
                    let c = base.as_bytes()[3] as u32 - b'0' as u32;
                    let r = base.as_bytes()[5] as u32 - b'0' as u32;
                    let elem = self.resolve_type(&args[0], depth + 1)?;
                    if let ResolvedType::Scalar(sc @ (ScalarTy::F32 | ScalarTy::F16)) = elem {
                        return Ok(ResolvedType::Matrix(c, r, sc));
                    }
                    return Err(format!("invalid matrix element type `{}`", args[0]));
                }
                "array" => {
                    if args.is_empty() || args.len() > 2 {
                        return Err(format!("invalid array template arguments in `{s}`"));
                    }
                    let elem = self.resolve_type(&args[0], depth + 1)?;
                    let align = self.align_of(&elem).unwrap_or(0);
                    let size = self.size_of(&elem).unwrap_or(0);
                    let stride = if align > 0 && size > 0 {
                        round_up(size, align)
                    } else {
                        0
                    };
                    if args.len() == 1 {
                        return Ok(ResolvedType::RuntimeArray {
                            elem: Box::new(elem),
                            stride,
                        });
                    }
                    match self.eval.eval_expr(&args[1], 0) {
                        IntEval::Const(n) if n > 0 && n <= u32::MAX as i128 => {
                            return Ok(ResolvedType::Array {
                                elem: Box::new(elem),
                                count: n as u32,
                                stride,
                            });
                        }
                        IntEval::Override { .. } => {
                            return Ok(ResolvedType::Other(s.to_string()));
                        }
                        _ => {
                            return Ok(ResolvedType::Other(s.to_string()));
                        }
                    }
                }
                "atomic" if args.len() == 1 => {
                    let elem = self.resolve_type(&args[0], depth + 1)?;
                    return Ok(ResolvedType::Atomic(Box::new(elem)));
                }
                _ => {
                    return Ok(ResolvedType::Other(s.to_string()));
                }
            }
        }

        if let Some(alias_rhs) = self.aliases.get(s).cloned() {
            return self.resolve_type(&alias_rhs, depth + 1);
        }

        if self.raw_structs.contains_key(s) {
            self.ensure_struct_computed(s, depth + 1)?;
            return Ok(ResolvedType::Struct(s.to_string()));
        }

        Ok(ResolvedType::Other(s.to_string()))
    }

    fn validate_override_buffer_size(&self, n: i128) -> Result<(), String> {
        let align_req = if self.f16_enabled { 2i128 } else { 4i128 };
        if n <= 0 {
            return Err(format!("override buffer size `{n}` must be greater than 0"));
        }
        if n % align_req != 0 {
            return Err(format!(
                "override buffer size `{n}` must be a multiple of {align_req}"
            ));
        }
        if n > u32::MAX as i128 {
            return Err(format!("override buffer size `{n}` exceeds u32 range"));
        }
        Ok(())
    }

    fn parse_sized_buffer_type(&self, angle_part: &str) -> Result<ResolvedType, String> {
        let Some(close) = find_matching_angle(angle_part, 0) else {
            return Err("unterminated `buffer<...>` template list".to_string());
        };
        if !angle_part[close + 1..].trim().is_empty() {
            return Err(format!("unexpected tokens after `buffer<...>`: `{angle_part}`"));
        }
        let inner = angle_part[1..close].trim();
        if inner.is_empty() {
            return Err("`buffer<>` requires a positive size expression".to_string());
        }
        let args: Vec<String> = split_top_level_type_args(inner)
            .into_iter()
            .filter(|a| !a.is_empty())
            .collect();
        if args.len() != 1 {
            return Err(format!("`buffer<...>` takes exactly 1 argument, got {}", args.len()));
        }

        let size_expr = args[0].trim();
        let align_req = if self.f16_enabled { 2i128 } else { 4i128 };
        match self.eval.eval_expr(size_expr, 0) {
            IntEval::Const(n) => {
                if n <= 0 {
                    return Err(format!("buffer size `{n}` must be greater than 0"));
                }
                if n % align_req != 0 {
                    return Err(format!(
                        "buffer size `{n}` must be a multiple of {align_req}"
                    ));
                }
                if n > u32::MAX as i128 {
                    return Err(format!("buffer size `{n}` exceeds u32 range"));
                }
                Ok(ResolvedType::Buffer(BufferSpec::SizedConst(n as u64)))
            }
            IntEval::Override {
                val,
                single_override,
            } => {
                if let Some(n) = val {
                    if self.eval.constants.is_some() {
                        self.validate_override_buffer_size(n)?;
                    }
                }
                Ok(ResolvedType::Buffer(BufferSpec::SizedOverride {
                    expr: size_expr.to_string(),
                    canonical_override: single_override,
                    resolved: val,
                }))
            }
            IntEval::TypeError(msg) => Err(format!("invalid buffer size `{size_expr}`: {msg}")),
            IntEval::NonConst => Err(format!(
                "buffer size `{size_expr}` must be a const-expression or override-expression"
            )),
        }
    }

    fn ensure_struct_computed(&mut self, name: &str, depth: usize) -> Result<(), String> {
        if self.structs.contains_key(name) {
            return Ok(());
        }
        let Some(raw_members) = self.raw_structs.get(name).cloned() else {
            return Err(format!("unknown struct `{name}`"));
        };

        let mut members = Vec::with_capacity(raw_members.len());
        let mut cur_offset = 0u64;
        let mut struct_align = 1u64;
        let mut array_offset = None;
        let mut runtime_elem_stride = None;
        let mut host_shareable = true;
        let mut contains_buffer = false;
        let mut layout_error: Option<String> = None;

        let last_idx = raw_members.len().saturating_sub(1);
        for (idx, (align_attr, size_attr, member_name, ty_str)) in raw_members.into_iter().enumerate()
        {
            let ty = self.resolve_type(&ty_str, depth + 1)?;
            if self.type_contains_buffer(&ty) {
                contains_buffer = true;
            }
            if !self.is_host_shareable(&ty) {
                host_shareable = false;
            }
            if layout_error.is_none() {
                layout_error = self.type_layout_error(&ty);
            }

            let base_align = self.align_of(&ty).unwrap_or(1);
            let explicit_align = match align_attr {
                Some(expr) => match self.eval.eval_expr(&expr, 0) {
                    IntEval::Const(v) if v > 0 && v <= u32::MAX as i128 => {
                        let v_u64 = v as u64;
                        if !v_u64.is_power_of_two() {
                            if layout_error.is_none() {
                                layout_error = Some(format!(
                                    "struct `{name}` member `{member_name}` `@align({expr})` value `{v_u64}` must be a power of 2"
                                ));
                            }
                            None
                        } else if v_u64 < base_align {
                            if layout_error.is_none() {
                                layout_error = Some(format!(
                                    "struct `{name}` member `{member_name}` `@align({expr})` value `{v_u64}` is smaller than required alignment `{base_align}`"
                                ));
                            }
                            None
                        } else {
                            Some(v_u64)
                        }
                    }
                    _ => {
                        if layout_error.is_none() {
                            layout_error = Some(format!(
                                "struct `{name}` member `{member_name}` has unresolved or invalid `@align({expr})`"
                            ));
                        }
                        None
                    }
                },
                None => None,
            };
            let member_align = explicit_align.unwrap_or(base_align).max(base_align);
            let offset = round_up(cur_offset, member_align);
            struct_align = struct_align.max(member_align);

            if let ResolvedType::RuntimeArray { stride, .. } = &ty {
                if let Some(expr) = size_attr {
                    if layout_error.is_none() {
                        layout_error = Some(format!(
                            "struct `{name}` member `{member_name}` cannot have `@size({expr})` on runtime-sized array"
                        ));
                    }
                }
                if idx == last_idx {
                    array_offset = Some(offset);
                    runtime_elem_stride = Some(*stride);
                } else {
                    host_shareable = false;
                }
            } else if !self.has_fixed_footprint(&ty) {
                host_shareable = false;
            } else {
                let base_size = self.size_of(&ty).unwrap_or(0);
                let explicit_size = match size_attr {
                    Some(expr) => match self.eval.eval_expr(&expr, 0) {
                        IntEval::Const(v) if v > 0 && v <= u32::MAX as i128 => {
                            let v_u64 = v as u64;
                            if v_u64 < base_size {
                                if layout_error.is_none() {
                                    layout_error = Some(format!(
                                        "struct `{name}` member `{member_name}` `@size({expr})` value `{v_u64}` is smaller than member size `{base_size}`"
                                    ));
                                }
                                None
                            } else {
                                Some(v_u64)
                            }
                        }
                        _ => {
                            if layout_error.is_none() {
                                layout_error = Some(format!(
                                    "struct `{name}` member `{member_name}` has unresolved or invalid `@size({expr})`"
                                ));
                            }
                            None
                        }
                    },
                    None => None,
                };
                let member_size = explicit_size.unwrap_or(base_size).max(base_size);
                cur_offset = offset + member_size;
            }

            members.push(StructMemberInfo {
                name: member_name,
                ty,
                offset,
            });
        }

        let size = if array_offset.is_some() {
            None
        } else {
            Some(round_up(cur_offset, struct_align))
        };

        self.structs.insert(
            name.to_string(),
            StructInfo {
                members,
                align: struct_align,
                size,
                array_offset,
                runtime_elem_stride,
                host_shareable,
                contains_buffer,
                layout_error,
            },
        );
        Ok(())
    }

    fn type_layout_error(&self, ty: &ResolvedType) -> Option<String> {
        match ty {
            ResolvedType::Struct(name) => {
                self.structs.get(name).and_then(|s| s.layout_error.clone())
            }
            ResolvedType::Array { elem, .. } | ResolvedType::RuntimeArray { elem, .. } => {
                self.type_layout_error(elem)
            }
            _ => None,
        }
    }

    fn type_contains_buffer(&self, ty: &ResolvedType) -> bool {
        match ty {
            ResolvedType::Buffer(_) => true,
            ResolvedType::Ptr { pointee, .. } => self.type_contains_buffer(pointee),
            ResolvedType::Array { elem, .. } | ResolvedType::RuntimeArray { elem, .. } => {
                self.type_contains_buffer(elem)
            }
            ResolvedType::Struct(name) => self
                .structs
                .get(name)
                .is_some_and(|s| s.contains_buffer),
            _ => false,
        }
    }

    fn type_uses_f16(&self, ty: &ResolvedType) -> bool {
        match ty {
            ResolvedType::Scalar(ScalarTy::F16)
            | ResolvedType::Vector(_, ScalarTy::F16)
            | ResolvedType::Matrix(_, _, ScalarTy::F16) => true,
            ResolvedType::Ptr { pointee, .. } | ResolvedType::Atomic(pointee) => {
                self.type_uses_f16(pointee)
            }
            ResolvedType::Array { elem, .. } | ResolvedType::RuntimeArray { elem, .. } => {
                self.type_uses_f16(elem)
            }
            ResolvedType::Struct(name) => self
                .structs
                .get(name)
                .is_some_and(|s| s.members.iter().any(|m| self.type_uses_f16(&m.ty))),
            _ => false,
        }
    }

    fn is_host_shareable(&self, ty: &ResolvedType) -> bool {
        match ty {
            ResolvedType::Scalar(sc) => sc.is_host_shareable(),
            ResolvedType::Vector(_, sc) => sc.is_host_shareable(),
            ResolvedType::Matrix(_, _, sc) => matches!(sc, ScalarTy::F32 | ScalarTy::F16),
            ResolvedType::Array { elem, count, .. } => {
                *count > 0 && self.is_host_shareable(elem) && self.has_fixed_footprint(elem)
            }
            ResolvedType::RuntimeArray { elem, .. } => {
                self.is_host_shareable(elem) && self.has_fixed_footprint(elem)
            }
            ResolvedType::Struct(name) => self
                .structs
                .get(name)
                .is_some_and(|s| s.host_shareable && !s.contains_buffer),
            ResolvedType::Buffer(_)
            | ResolvedType::Atomic(_)
            | ResolvedType::Ptr { .. }
            | ResolvedType::Other(_) => false,
        }
    }

    fn has_fixed_footprint(&self, ty: &ResolvedType) -> bool {
        match ty {
            ResolvedType::Scalar(_) | ResolvedType::Vector(_, _) | ResolvedType::Matrix(_, _, _) => {
                true
            }
            ResolvedType::Array { elem, .. } => self.has_fixed_footprint(elem),
            ResolvedType::Struct(name) => self
                .structs
                .get(name)
                .is_some_and(|s| s.size.is_some()),
            ResolvedType::RuntimeArray { .. }
            | ResolvedType::Buffer(_)
            | ResolvedType::Ptr { .. }
            | ResolvedType::Atomic(_)
            | ResolvedType::Other(_) => false,
        }
    }

    fn align_of(&self, ty: &ResolvedType) -> Option<u64> {
        match ty {
            ResolvedType::Scalar(sc) if sc.is_host_shareable() => Some(sc.size()),
            ResolvedType::Vector(n, sc) if sc.is_host_shareable() => {
                let w = sc.size();
                Some(match n {
                    2 => 2 * w,
                    3 | 4 => 4 * w,
                    _ => return None,
                })
            }
            ResolvedType::Matrix(_, r, sc) if sc.is_host_shareable() => {
                self.align_of(&ResolvedType::Vector(*r, *sc))
            }
            ResolvedType::Array { elem, .. } | ResolvedType::RuntimeArray { elem, .. } => {
                self.align_of(elem)
            }
            ResolvedType::Struct(name) => self.structs.get(name).map(|s| s.align),
            _ => None,
        }
    }

    fn size_of(&self, ty: &ResolvedType) -> Option<u64> {
        match ty {
            ResolvedType::Scalar(sc) if sc.is_host_shareable() => Some(sc.size()),
            ResolvedType::Vector(n, sc) if sc.is_host_shareable() => Some(*n as u64 * sc.size()),
            ResolvedType::Matrix(c, r, sc) if sc.is_host_shareable() => {
                let col_align = self.align_of(&ResolvedType::Vector(*r, *sc))?;
                let col_size = self.size_of(&ResolvedType::Vector(*r, *sc))?;
                let col_stride = round_up(col_size, col_align);
                Some(*c as u64 * col_stride)
            }
            ResolvedType::Array { count, stride, .. } => Some(*count as u64 * *stride),
            ResolvedType::Struct(name) => self.structs.get(name).and_then(|s| s.size),
            _ => None,
        }
    }

    fn array_offset(&self, ty: &ResolvedType) -> u64 {
        match ty {
            ResolvedType::Struct(name) => self
                .structs
                .get(name)
                .and_then(|s| s.array_offset)
                .unwrap_or(0),
            _ => 0,
        }
    }

    fn runtime_array_stride(&self, ty: &ResolvedType) -> Option<u64> {
        match ty {
            ResolvedType::RuntimeArray { stride, .. } => Some(*stride),
            ResolvedType::Struct(name) => self
                .structs
                .get(name)
                .and_then(|s| s.runtime_elem_stride),
            _ => None,
        }
    }

    fn min_type_size(&self, ty: &ResolvedType) -> Option<u64> {
        if let Some(sz) = self.size_of(ty) {
            return Some(sz);
        }
        match ty {
            ResolvedType::RuntimeArray { stride, .. } => Some(*stride),
            ResolvedType::Struct(name) => {
                let info = self.structs.get(name)?;
                Some(info.array_offset? + info.runtime_elem_stride?)
            }
            _ => None,
        }
    }

    fn wgsl_type_name(&self, ty: &ResolvedType) -> String {
        match ty {
            ResolvedType::Scalar(sc) => sc.wgsl().to_string(),
            ResolvedType::Vector(n, sc) => format!("vec{n}<{}>", sc.wgsl()),
            ResolvedType::Matrix(c, r, sc) => format!("mat{c}x{r}<{}>", sc.wgsl()),
            ResolvedType::Array { elem, count, .. } => {
                format!("array<{}, {count}>", self.wgsl_type_name(elem))
            }
            ResolvedType::RuntimeArray { elem, .. } => {
                format!("array<{}>", self.wgsl_type_name(elem))
            }
            ResolvedType::Struct(name) => name.clone(),
            _ => String::new(),
        }
    }

    fn mangled_type_name(&self, ty: &ResolvedType) -> String {
        match ty {
            ResolvedType::Scalar(sc) => sc.wgsl().to_string(),
            ResolvedType::Vector(n, sc) => format!("v{n}_{}", sc.wgsl()),
            ResolvedType::Matrix(c, r, sc) => format!("m{c}x{r}_{}", sc.wgsl()),
            ResolvedType::Array { elem, count, .. } => {
                format!("a{count}_{}", self.mangled_type_name(elem))
            }
            ResolvedType::RuntimeArray { elem, .. } => {
                format!("ra_{}", self.mangled_type_name(elem))
            }
            ResolvedType::Struct(name) => format!("s_{name}"),
            _ => "unk".to_string(),
        }
    }

    fn types_equal(&self, a: &ResolvedType, b: &ResolvedType) -> bool {
        match (a, b) {
            (ResolvedType::Scalar(x), ResolvedType::Scalar(y)) => x == y,
            (ResolvedType::Vector(n1, s1), ResolvedType::Vector(n2, s2)) => n1 == n2 && s1 == s2,
            (ResolvedType::Matrix(c1, r1, s1), ResolvedType::Matrix(c2, r2, s2)) => {
                c1 == c2 && r1 == r2 && s1 == s2
            }
            (
                ResolvedType::Array {
                    elem: e1,
                    count: c1,
                    ..
                },
                ResolvedType::Array {
                    elem: e2,
                    count: c2,
                    ..
                },
            ) => c1 == c2 && self.types_equal(e1, e2),
            (
                ResolvedType::RuntimeArray { elem: e1, .. },
                ResolvedType::RuntimeArray { elem: e2, .. },
            ) => self.types_equal(e1, e2),
            (ResolvedType::Struct(n1), ResolvedType::Struct(n2)) => n1 == n2,
            (ResolvedType::Buffer(b1), ResolvedType::Buffer(b2)) => buffer_specs_equal(b1, b2),
            (
                ResolvedType::Ptr {
                    space: s1,
                    pointee: p1,
                    access: a1,
                },
                ResolvedType::Ptr {
                    space: s2,
                    pointee: p2,
                    access: a2,
                },
            ) => s1 == s2 && a1 == a2 && self.types_equal(p1, p2),
            _ => false,
        }
    }
}

fn buffer_specs_equal(a: &BufferSpec, b: &BufferSpec) -> bool {
    match (a, b) {
        (BufferSpec::Unsized, BufferSpec::Unsized) => true,
        (BufferSpec::SizedConst(x), BufferSpec::SizedConst(y)) => x == y,
        (
            BufferSpec::SizedOverride {
                canonical_override: Some(x),
                ..
            },
            BufferSpec::SizedOverride {
                canonical_override: Some(y),
                ..
            },
        ) => x == y,
        _ => false,
    }
}

fn buffer_arg_matches_param(arg: &BufferSpec, param: &BufferSpec) -> bool {
    match (arg, param) {
        (_, BufferSpec::Unsized) => true,
        (BufferSpec::SizedConst(na), BufferSpec::SizedConst(np)) => na >= np,
        (
            BufferSpec::SizedOverride {
                canonical_override: Some(a),
                ..
            },
            BufferSpec::SizedOverride {
                canonical_override: Some(p),
                ..
            },
        ) => a == p,
        _ => false,
    }
}

fn effective_buffer_spec(arg: &BufferSpec, param: &BufferSpec) -> BufferSpec {
    match (arg, param) {
        (a, BufferSpec::Unsized) => a.clone(),
        (BufferSpec::SizedConst(na), BufferSpec::SizedConst(np)) => {
            BufferSpec::SizedConst((*na).min(*np))
        }
        (_, p) => p.clone(),
    }
}

fn parse_matrix_alias(s: &str) -> Option<(u32, u32, ScalarTy)> {
    let rest = s.strip_prefix("mat")?;
    let bytes = rest.as_bytes();
    if bytes.len() != 4 || bytes[1] != b'x' {
        return None;
    }
    let c = (bytes[0] as char).to_digit(10)?;
    let r = (bytes[2] as char).to_digit(10)?;
    if !(2..=4).contains(&c) || !(2..=4).contains(&r) {
        return None;
    }
    let sc = match bytes[3] {
        b'f' => ScalarTy::F32,
        b'h' => ScalarTy::F16,
        _ => return None,
    };
    Some((c, r, sc))
}

fn parse_template_type(s: &str) -> Result<Option<(&str, Vec<String>)>, String> {
    let Some(lt) = s.find('<') else {
        return Ok(None);
    };
    let base = s[..lt].trim();
    if !is_plain_ident(base) {
        return Ok(None);
    }
    let Some(gt) = find_matching_angle(s, lt) else {
        return Err(format!("unterminated template list in `{s}`"));
    };
    if !s[gt + 1..].trim().is_empty() {
        return Ok(None);
    }
    let inner = s[lt + 1..gt].trim();
    let args = if inner.is_empty() {
        Vec::new()
    } else {
        split_top_level_type_args(inner)
            .into_iter()
            .filter(|a| !a.is_empty())
            .collect()
    };
    Ok(Some((base, args)))
}

fn type_needs_subword_f16_store(env: &TypeEnv<'_>, ty: &ResolvedType) -> bool {
    match ty {
        ResolvedType::Scalar(ScalarTy::F16)
        | ResolvedType::Vector(3, ScalarTy::F16)
        | ResolvedType::Matrix(_, 3, ScalarTy::F16) => true,
        ResolvedType::Array { elem, .. } | ResolvedType::RuntimeArray { elem, .. } => {
            type_needs_subword_f16_store(env, elem)
        }
        ResolvedType::Struct(name) => env
            .structs
            .get(name)
            .is_some_and(|s| s.members.iter().any(|m| type_needs_subword_f16_store(env, &m.ty))),
        _ => false,
    }
}

struct HelperGen {
    helpers: BTreeMap<String, String>,
    buf_clamps: HashMap<String, Option<u64>>,
    uniform_bufs: HashMap<String, u64>,
    atomic_bufs: HashSet<String>,
    requested_loads: BTreeMap<String, (String, ResolvedType)>,
    requested_stores: BTreeMap<String, (String, ResolvedType)>,
}

impl HelperGen {
    fn new() -> Self {
        Self {
            helpers: BTreeMap::new(),
            buf_clamps: HashMap::new(),
            uniform_bufs: HashMap::new(),
            atomic_bufs: HashSet::new(),
            requested_loads: BTreeMap::new(),
            requested_stores: BTreeMap::new(),
        }
    }

    fn ensure_rem_len(&mut self) -> &'static str {
        const NAME: &str = "_pe_bv_rem_len";
        self.helpers.entry(NAME.to_string()).or_insert_with(|| {
            format!(
                "fn {NAME}(_buf_len : u32, _off : u32) -> u32 {{\n  return select(0u, _buf_len - _off, _buf_len >= _off);\n}}"
            )
        });
        NAME
    }

    fn ensure_rt_idx(&mut self) -> &'static str {
        const NAME: &str = "_pe_bv_rt_idx";
        self.helpers.entry(NAME.to_string()).or_insert_with(|| {
            format!(
                "fn {NAME}(_off : u32, _buf_len : u32, _idx : u32, _stride : u32) -> u32 {{\n  let _rem = select(0u, _buf_len - _off, _buf_len >= _off);\n  let _clamped = min(_idx, max(_rem / _stride, 1u) - 1u);\n  return _off + _clamped * _stride;\n}}"
            )
        });
        NAME
    }

    fn ensure_sized_rt_idx(&mut self) -> &'static str {
        const NAME: &str = "_pe_bv_sized_rt_idx";
        self.helpers.entry(NAME.to_string()).or_insert_with(|| {
            format!(
                "fn {NAME}(_off : u32, _sz : u32, _idx : u32, _stride : u32) -> u32 {{\n  let _cap = max(_sz / _stride, 1u) - 1u;\n  return _off + min(_idx, _cap) * _stride;\n}}"
            )
        });
        NAME
    }

    fn ensure_arr_len(&mut self) -> &'static str {
        const NAME: &str = "_pe_bv_arr_len";
        self.helpers.entry(NAME.to_string()).or_insert_with(|| {
            format!(
                "fn {NAME}(_off : u32, _sz : u32, _stride : u32) -> u32 {{\n  return (_sz / _stride) + (_off & 0u);\n}}"
            )
        });
        NAME
    }

    fn ensure_keep_off(&mut self) -> &'static str {
        const NAME: &str = "_pe_bv_keep_off";
        self.helpers.entry(NAME.to_string()).or_insert_with(|| {
            format!(
                "fn {NAME}(_off : u32, _sz : u32) -> u32 {{\n  return _off + (_sz & 0u);\n}}"
            )
        });
        NAME
    }

    fn ensure_stub_load(&mut self, env: &TypeEnv<'_>, ty: &ResolvedType) -> String {
        let mangled = env.mangled_type_name(ty);
        let fn_name = format!("_pe_bv_stub_{mangled}");
        self.helpers.entry(fn_name.clone()).or_insert_with(|| {
            let wgsl_ty = env.wgsl_type_name(ty);
            format!(
                "fn {fn_name}(_off : u32) -> {wgsl_ty} {{\n  var _z : {wgsl_ty};\n  return _z;\n}}"
            )
        });
        fn_name
    }

    fn word_index_expr(&self, buf: &str, off_expr: &str) -> String {
        let base = format!("(({off_expr}) >> 2u)");
        if let Some(Some(words)) = self.buf_clamps.get(buf) {
            let max_idx = words.saturating_sub(1);
            format!("min({base}, {max_idx}u)")
        } else {
            base
        }
    }

    fn word_read_expr(&self, buf: &str, off_expr: &str) -> String {
        if let Some(&vec4_count) = self.uniform_bufs.get(buf) {
            let wi = format!("(({off_expr}) >> 2u)");
            let max_v = vec4_count.saturating_sub(1);
            format!("{buf}[min(({wi}) >> 2u, {max_v}u)][({wi}) & 3u]")
        } else {
            let wi = self.word_index_expr(buf, off_expr);
            if self.atomic_bufs.contains(buf) {
                format!("atomicLoad(&{buf}[{wi}])")
            } else {
                format!("{buf}[{wi}]")
            }
        }
    }

    fn word_write_stmt(&self, buf: &str, wi_expr: &str, val_expr: &str) -> String {
        if self.atomic_bufs.contains(buf) {
            format!("atomicStore(&{buf}[{wi_expr}], {val_expr});")
        } else {
            format!("{buf}[{wi_expr}] = {val_expr};")
        }
    }

    fn ensure_load(&mut self, env: &TypeEnv<'_>, buf: &str, ty: &ResolvedType) -> String {
        let mangled = env.mangled_type_name(ty);
        let fn_name = format!("_pe_bv_ld_{buf}_{mangled}");
        self.requested_loads
            .entry(fn_name.clone())
            .or_insert_with(|| (buf.to_string(), ty.clone()));
        fn_name
    }

    fn ensure_store(&mut self, env: &TypeEnv<'_>, buf: &str, ty: &ResolvedType) -> String {
        let mangled = env.mangled_type_name(ty);
        let fn_name = format!("_pe_bv_st_{buf}_{mangled}");
        self.requested_stores
            .entry(fn_name.clone())
            .or_insert_with(|| (buf.to_string(), ty.clone()));
        if !self.uniform_bufs.contains_key(buf) && type_needs_subword_f16_store(env, ty) {
            self.atomic_bufs.insert(buf.to_string());
        }
        fn_name
    }

    fn materialize(&mut self, env: &TypeEnv<'_>) {
        let loads: Vec<(String, ResolvedType)> = self.requested_loads.values().cloned().collect();
        for (buf, ty) in loads {
            self.build_load(env, &buf, &ty);
        }

        let stores: Vec<(String, ResolvedType)> = self.requested_stores.values().cloned().collect();
        for (buf, ty) in stores {
            self.build_store(env, &buf, &ty);
        }
    }

    fn build_load(&mut self, env: &TypeEnv<'_>, buf: &str, ty: &ResolvedType) -> String {
        let mangled = env.mangled_type_name(ty);
        let fn_name = format!("_pe_bv_ld_{buf}_{mangled}");
        if self.helpers.contains_key(&fn_name) {
            return fn_name;
        }
        // Insert placeholder to prevent infinite recursion.
        self.helpers.insert(fn_name.clone(), String::new());

        let wgsl_ty = env.wgsl_type_name(ty);
        let body = match ty {
            ResolvedType::Scalar(ScalarTy::U32) => {
                let w = self.word_read_expr(buf, "_off");
                format!("return {w};")
            }
            ResolvedType::Scalar(ScalarTy::I32) => {
                let w = self.word_read_expr(buf, "_off");
                format!("return bitcast<i32>({w});")
            }
            ResolvedType::Scalar(ScalarTy::F32) => {
                let w = self.word_read_expr(buf, "_off");
                format!("return bitcast<f32>({w});")
            }
            ResolvedType::Scalar(ScalarTy::F16) => {
                let w = self.word_read_expr(buf, "_off");
                format!(
                    "let _p = vec2<f16>(unpack2x16float({w}));\n  return select(_p.x, _p.y, ((_off) & 2u) != 0u);"
                )
            }
            ResolvedType::Vector(n, ScalarTy::F16) => {
                let w0 = self.word_read_expr(buf, "_off");
                let w1 = self.word_read_expr(buf, "_off + 4u");
                match n {
                    2 => format!("return vec2<f16>(unpack2x16float({w0}));"),
                    3 => format!(
                        "let _p0 = vec2<f16>(unpack2x16float({w0}));\n  let _p1 = vec2<f16>(unpack2x16float({w1}));\n  return vec3<f16>(_p0.x, _p0.y, _p1.x);"
                    ),
                    4 => format!(
                        "let _p0 = vec2<f16>(unpack2x16float({w0}));\n  let _p1 = vec2<f16>(unpack2x16float({w1}));\n  return vec4<f16>(_p0.x, _p0.y, _p1.x, _p1.y);"
                    ),
                    _ => unreachable!(),
                }
            }
            ResolvedType::Vector(n, sc) => {
                let sc_fn = self.build_load(env, buf, &ResolvedType::Scalar(*sc));
                let mut lanes = Vec::with_capacity(*n as usize);
                for i in 0..*n {
                    lanes.push(format!("{sc_fn}(_off + {}u)", i as u64 * sc.size()));
                }
                format!("return {wgsl_ty}({});", lanes.join(", "))
            }
            ResolvedType::Matrix(c, r, sc) => {
                let col_ty = ResolvedType::Vector(*r, *sc);
                let col_fn = self.build_load(env, buf, &col_ty);
                let col_align = env.align_of(&col_ty).unwrap_or(4);
                let col_size = env.size_of(&col_ty).unwrap_or(4);
                let col_stride = round_up(col_size, col_align);
                let mut cols = Vec::with_capacity(*c as usize);
                for col in 0..*c {
                    cols.push(format!("{col_fn}(_off + {}u)", col as u64 * col_stride));
                }
                format!("return {wgsl_ty}({});", cols.join(", "))
            }
            ResolvedType::Array {
                elem,
                count,
                stride,
            } => {
                let elem_fn = self.build_load(env, buf, elem);
                format!(
                    "var _res : {wgsl_ty};\n  for (var _i : u32 = 0u; _i < {count}u; _i = _i + 1u) {{\n    _res[_i] = {elem_fn}(_off + _i * {stride}u);\n  }}\n  return _res;"
                )
            }
            ResolvedType::Struct(name) => {
                let members = env
                    .structs
                    .get(name)
                    .map(|s| s.members.clone())
                    .unwrap_or_default();
                let mut fields = Vec::with_capacity(members.len());
                for m in &members {
                    let m_fn = self.build_load(env, buf, &m.ty);
                    fields.push(format!("{m_fn}(_off + {}u)", m.offset));
                }
                format!("return {name}({});", fields.join(", "))
            }
            _ => String::new(),
        };

        let def = format!("fn {fn_name}(_off : u32) -> {wgsl_ty} {{\n  {body}\n}}");
        self.helpers.insert(fn_name.clone(), def);
        fn_name
    }

    fn build_store(&mut self, env: &TypeEnv<'_>, buf: &str, ty: &ResolvedType) -> String {
        let mangled = env.mangled_type_name(ty);
        let fn_name = format!("_pe_bv_st_{buf}_{mangled}");
        if self.helpers.contains_key(&fn_name) {
            return fn_name;
        }
        self.helpers.insert(fn_name.clone(), String::new());

        let wgsl_ty = env.wgsl_type_name(ty);
        let body = match ty {
            ResolvedType::Scalar(ScalarTy::U32) => {
                let wi = self.word_index_expr(buf, "_off");
                self.word_write_stmt(buf, &wi, "_val")
            }
            ResolvedType::Scalar(ScalarTy::I32) => {
                let wi = self.word_index_expr(buf, "_off");
                self.word_write_stmt(buf, &wi, "bitcast<u32>(_val)")
            }
            ResolvedType::Scalar(ScalarTy::F32) => {
                let wi = self.word_index_expr(buf, "_off");
                self.word_write_stmt(buf, &wi, "bitcast<u32>(_val)")
            }
            ResolvedType::Scalar(ScalarTy::F16) => {
                let wi = self.word_index_expr(buf, "_off");
                if self.atomic_bufs.contains(buf) {
                    format!(
                        "let _wi = {wi};\n  let _bits = pack2x16float(vec2<f32>(f32(_val), 0.0f)) & 0xffffu;\n  let _hi = ((_off) & 2u) != 0u;\n  loop {{\n    let _old = atomicLoad(&{buf}[_wi]);\n    let _next = select((_old & 0xffff0000u) | _bits, (_old & 0x0000ffffu) | (_bits << 16u), _hi);\n    if (atomicCompareExchangeWeak(&{buf}[_wi], _old, _next).exchanged) {{ break; }}\n  }}"
                    )
                } else {
                    format!(
                        "let _wi = {wi};\n  let _old = {buf}[_wi];\n  let _bits = pack2x16float(vec2<f32>(f32(_val), 0.0f)) & 0xffffu;\n  {buf}[_wi] = select((_old & 0xffff0000u) | _bits, (_old & 0x0000ffffu) | (_bits << 16u), ((_off) & 2u) != 0u);"
                    )
                }
            }
            ResolvedType::Vector(n, ScalarTy::F16) => {
                let wi0 = self.word_index_expr(buf, "_off");
                let wi1 = self.word_index_expr(buf, "_off + 4u");
                match n {
                    2 => self.word_write_stmt(buf, &wi0, "pack2x16float(vec2<f32>(_val))"),
                    3 => {
                        let w0 = self.word_write_stmt(
                            buf,
                            &wi0,
                            "pack2x16float(vec2<f32>(f32(_val.x), f32(_val.y)))",
                        );
                        if self.atomic_bufs.contains(buf) {
                            format!(
                                "{w0}\n  let _wi1 = {wi1};\n  let _b1 = pack2x16float(vec2<f32>(f32(_val.z), 0.0f)) & 0xffffu;\n  loop {{\n    let _old = atomicLoad(&{buf}[_wi1]);\n    let _next = (_old & 0xffff0000u) | _b1;\n    if (atomicCompareExchangeWeak(&{buf}[_wi1], _old, _next).exchanged) {{ break; }}\n  }}"
                            )
                        } else {
                            format!(
                                "{w0}\n  let _wi1 = {wi1};\n  let _b1 = pack2x16float(vec2<f32>(f32(_val.z), 0.0f)) & 0xffffu;\n  {buf}[_wi1] = ({buf}[_wi1] & 0xffff0000u) | _b1;"
                            )
                        }
                    }
                    4 => {
                        let w0 =
                            self.word_write_stmt(buf, &wi0, "pack2x16float(vec2<f32>(_val.xy))");
                        let w1 =
                            self.word_write_stmt(buf, &wi1, "pack2x16float(vec2<f32>(_val.zw))");
                        format!("{w0}\n  {w1}")
                    }
                    _ => unreachable!(),
                }
            }
            ResolvedType::Vector(n, sc) => {
                let sc_fn = self.build_store(env, buf, &ResolvedType::Scalar(*sc));
                let mut stmts = Vec::with_capacity(*n as usize);
                for i in 0..*n {
                    stmts.push(format!("{sc_fn}(_off + {}u, _val[{i}u]);", i as u64 * sc.size()));
                }
                stmts.join("\n  ")
            }
            ResolvedType::Matrix(c, r, sc) => {
                let col_ty = ResolvedType::Vector(*r, *sc);
                let col_fn = self.build_store(env, buf, &col_ty);
                let col_align = env.align_of(&col_ty).unwrap_or(4);
                let col_size = env.size_of(&col_ty).unwrap_or(4);
                let col_stride = round_up(col_size, col_align);
                let mut stmts = Vec::with_capacity(*c as usize);
                for col in 0..*c {
                    stmts.push(format!(
                        "{col_fn}(_off + {}u, _val[{col}u]);",
                        col as u64 * col_stride
                    ));
                }
                stmts.join("\n  ")
            }
            ResolvedType::Array {
                elem,
                count,
                stride,
            } => {
                let elem_fn = self.build_store(env, buf, elem);
                format!(
                    "for (var _i : u32 = 0u; _i < {count}u; _i = _i + 1u) {{\n    {elem_fn}(_off + _i * {stride}u, _val[_i]);\n  }}"
                )
            }
            ResolvedType::Struct(name) => {
                let members = env
                    .structs
                    .get(name)
                    .map(|s| s.members.clone())
                    .unwrap_or_default();
                let mut stmts = Vec::with_capacity(members.len());
                for m in &members {
                    let m_fn = self.build_store(env, buf, &m.ty);
                    stmts.push(format!("{m_fn}(_off + {}u, _val.{});", m.offset, m.name));
                }
                stmts.join("\n  ")
            }
            _ => String::new(),
        };

        let def = format!("fn {fn_name}(_off : u32, _val : {wgsl_ty}) {{\n  {body}\n}}");
        self.helpers.insert(fn_name.clone(), def);
        fn_name
    }
}

struct Lowerer<'a> {
    orig_source: &'a str,
    scan: String,
    env: TypeEnv<'a>,
    bake_constants: Option<&'a HashMap<String, f64>>,
    selected_entry_point: Option<String>,
    reachable_fns: Option<HashSet<String>>,
    reachable_buffers: Option<HashSet<String>>,
    module_buffers: HashMap<String, BufferVarInfo>,
    fns: HashMap<String, FnDeclInfo>,
    fn_order: Vec<String>,
    helpers: HelperGen,
    clones: HashMap<String, String>,
    specialized_fn_names: HashSet<String>,
    clone_defs: Vec<String>,
    clone_counter: usize,
    temp_counter: usize,
    emit_validate_stubs: bool,
    errors: Vec<WgslMessage>,
    // Per-function min_binding_size contributions and call graph.
    direct_view_sizes: HashMap<String, HashMap<String, u64>>,
    direct_buf_refs: HashMap<String, HashSet<String>>,
    direct_callees: HashMap<String, HashSet<String>>,
    // Track alias & var spans to replace/blank.
    replacements: Vec<(usize, usize, String)>,
}

impl<'a> Lowerer<'a> {
    fn err(&mut self, offset: usize, len: usize, msg: impl Into<String>) {
        self.errors
            .push(wgsl_error_at(self.orig_source, offset, len.max(1), &msg.into()));
    }

    fn next_temp(&mut self, prefix: &str) -> String {
        self.temp_counter += 1;
        format!("_pe_bv_{prefix}_{}", self.temp_counter)
    }

    fn record_view_size(&mut self, fn_name: &str, root_var: &str, min_size: u64) {
        let entry = self
            .direct_view_sizes
            .entry(fn_name.to_string())
            .or_default()
            .entry(root_var.to_string())
            .or_insert(0);
        if min_size > *entry {
            *entry = min_size;
        }
        self.direct_buf_refs
            .entry(fn_name.to_string())
            .or_default()
            .insert(root_var.to_string());
    }

    fn record_buf_ref(&mut self, fn_name: &str, root_var: &str) {
        self.direct_buf_refs
            .entry(fn_name.to_string())
            .or_default()
            .insert(root_var.to_string());
    }

    fn record_callee(&mut self, caller: &str, callee: &str) {
        self.direct_callees
            .entry(caller.to_string())
            .or_default()
            .insert(callee.to_string());
    }

    fn collect_module_decls(&mut self) {
        let scan = self.scan.clone();
        let bytes = scan.as_bytes();
        let mut pos = 0usize;
        let mut depth = 0i32;

        // Pass 1: collect const, override, alias, struct declarations.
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
            if depth != 0 {
                pos = next_char_pos(&scan, pos);
                continue;
            }

            if bytes[pos] == b'@' {
                let attr_start = pos;
                let (attrs_end, id_attr) = parse_leading_attrs(&scan, attr_start);
                let after = skip_ws_and_comments(bytes, attrs_end);
                if let Some((kw, kw_end)) = read_ident(&scan, after) {
                    if kw == "override" {
                        if let Some((decl, next_pos)) = parse_override_decl(&scan, kw_end, id_attr)
                        {
                            self.env.eval.overrides.insert(decl.name.clone(), decl);
                            pos = next_pos;
                            continue;
                        }
                    }
                }
                pos = attrs_end.max(attr_start + 1);
                continue;
            }

            if let Some((kw, kw_end)) = read_ident(&scan, pos) {
                match kw {
                    "const" => {
                        if let Some((name, ty, rhs, next_pos)) = parse_const_decl(&scan, kw_end) {
                            if let Some(ty_str) = ty {
                                self.env.eval.const_tys.insert(name.clone(), ty_str);
                            }
                            self.env.eval.consts.insert(name, rhs);
                            pos = next_pos;
                            continue;
                        }
                    }
                    "override" => {
                        if let Some((decl, next_pos)) = parse_override_decl(&scan, kw_end, None) {
                            self.env.eval.overrides.insert(decl.name.clone(), decl);
                            pos = next_pos;
                            continue;
                        }
                    }
                    "alias" => {
                        if let Some((name, rhs, semi_end)) = parse_alias_decl(&scan, kw_end) {
                            self.env.aliases.insert(name, rhs);
                            pos = semi_end;
                            continue;
                        }
                    }
                    "struct" => {
                        if let Some((name, members, close_end)) = parse_struct_decl(&scan, kw_end) {
                            self.env.raw_structs.insert(name, members);
                            pos = close_end;
                            continue;
                        }
                    }
                    _ => {}
                }
                pos = kw_end;
                continue;
            }
            pos = next_char_pos(&scan, pos);
        }

        // Compute all struct layouts and validate no struct contains a buffer.
        let struct_names: Vec<String> = self.env.raw_structs.keys().cloned().collect();
        for name in struct_names {
            if let Err(e) = self.env.ensure_struct_computed(&name, 0) {
                if let Some(off) = find_keyword_from(&scan, &name, 0) {
                    self.err(off, name.len(), e);
                }
            } else if self.env.structs.get(&name).is_some_and(|s| s.contains_buffer) {
                if let Some(off) = find_keyword_from(&scan, &name, 0) {
                    self.err(
                        off,
                        name.len(),
                        format!("struct `{name}` cannot contain a buffer type"),
                    );
                }
            }
        }

        // Pass 2: validate aliases, collect module vars and functions.
        pos = 0;
        depth = 0;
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
            if depth != 0 {
                pos = next_char_pos(&scan, pos);
                continue;
            }

            let decl_start = pos;
            let (after_attrs, is_entry_point) = skip_all_leading_attrs(&scan, pos);
            let kw_pos = skip_ws_and_comments(bytes, after_attrs);
            let Some((kw, kw_end)) = read_ident(&scan, kw_pos) else {
                pos = if kw_pos > decl_start {
                    kw_pos
                } else {
                    next_char_pos(&scan, decl_start)
                };
                continue;
            };

            match kw {
                "alias" => {
                    if let Some((name, rhs, semi_end)) = parse_alias_decl(&scan, kw_end) {
                        self.validate_and_lower_alias(decl_start, semi_end, &name, &rhs);
                        pos = semi_end;
                        continue;
                    }
                    // Check for malformed `alias T = buffer<16;` (missing `>`).
                    if let Some(semi) = scan[kw_end..].find(';').map(|r| kw_end + r) {
                        let stmt = &scan[kw_end..semi];
                        if stmt.contains("buffer") && stmt.contains('<') {
                            self.err(decl_start, semi - decl_start, "malformed buffer type alias");
                        }
                        pos = semi + 1;
                        continue;
                    }
                }
                "var" => {
                    if let Some(next_pos) = self.parse_module_var(decl_start, kw_end) {
                        pos = next_pos;
                        continue;
                    }
                }
                "fn" => {
                    if let Some(next_pos) = self.parse_fn_decl(decl_start, kw_end, is_entry_point) {
                        pos = next_pos;
                        continue;
                    }
                }
                _ => {}
            }
            pos = kw_end;
        }
    }

    fn validate_and_lower_alias(&mut self, start: usize, end: usize, name: &str, rhs: &str) {
        let mentions_buffer = rhs.contains("buffer");
        let mentions_ptr = rhs.contains("ptr");
        if !mentions_buffer && !mentions_ptr {
            // Check if RHS resolves through another alias to buffer.
            if let Ok(resolved) = self.env.resolve_type(rhs, 0) {
                if self.env.type_contains_buffer(&resolved) {
                    self.validate_resolved_alias(start, end, &resolved);
                    self.replacements.push((start, end, String::new()));
                }
            }
            return;
        }

        match self.env.resolve_type(rhs, 0) {
            Ok(resolved) => {
                if self.env.type_contains_buffer(&resolved) {
                    self.validate_resolved_alias(start, end, &resolved);
                    self.replacements.push((start, end, String::new()));
                } else if let ResolvedType::Ptr {
                    space: space @ (AddrSpace::Uniform | AddrSpace::Workgroup),
                    pointee,
                    ..
                } = &resolved
                {
                    if matches!(**pointee, ResolvedType::RuntimeArray { .. }) {
                        // WGSL buffer_view allows ptr<uniform|workgroup, array<T>>.
                        // Validate pointee is host-shareable and blank alias for naga 29.
                        if !self.env.is_host_shareable(pointee) {
                            self.err(
                                start,
                                end - start,
                                format!("alias `{name}` pointer pointee is not host-shareable"),
                            );
                        } else {
                            let space_str = match space {
                                AddrSpace::Uniform => "uniform",
                                AddrSpace::Workgroup => "workgroup",
                                _ => unreachable!(),
                            };
                            if let ResolvedType::RuntimeArray { elem, .. } = pointee.as_ref() {
                                let elem_wgsl = self.env.wgsl_type_name(elem);
                                if !elem_wgsl.is_empty() {
                                    self.replacements.push((
                                        start,
                                        end,
                                        format!("alias {name} = ptr<{space_str}, array<{elem_wgsl}, 1>>;"),
                                    ));
                                }
                            }
                        }
                    }
                }
            }
            Err(msg) => {
                if mentions_buffer {
                    self.err(start, end - start, msg);
                }
            }
        }
    }

    fn validate_resolved_alias(&mut self, start: usize, end: usize, ty: &ResolvedType) {
        match ty {
            ResolvedType::Ptr {
                space,
                pointee,
                access,
            } => {
                if let ResolvedType::Buffer(spec) = pointee.as_ref() {
                    self.validate_buffer_ptr_type(start, end - start, *space, *access, spec);
                } else if self.env.type_contains_buffer(pointee) {
                    self.err(start, end - start, "nested buffer type is not allowed");
                }
            }
            ResolvedType::Array { elem, .. } | ResolvedType::RuntimeArray { elem, .. } => {
                if self.env.type_contains_buffer(elem) {
                    self.err(start, end - start, "array element type cannot be a buffer");
                }
            }
            _ => {}
        }
    }

    fn validate_buffer_ptr_type(
        &mut self,
        offset: usize,
        len: usize,
        space: AddrSpace,
        access: AccessMode,
        spec: &BufferSpec,
    ) {
        if !matches!(
            space,
            AddrSpace::Storage | AddrSpace::Uniform | AddrSpace::Workgroup
        ) {
            self.err(
                offset,
                len,
                "buffer pointer is only allowed in storage, uniform, or workgroup address spaces",
            );
            return;
        }
        if matches!(space, AddrSpace::Storage) && access == AccessMode::Write {
            self.err(offset, len, "write-only storage access mode is invalid");
            return;
        }
        if matches!(spec, BufferSpec::SizedOverride { .. }) && space != AddrSpace::Workgroup {
            self.err(
                offset,
                len,
                "override-sized buffer is only allowed in the workgroup address space",
            );
        }
    }

    fn parse_module_var(&mut self, decl_start: usize, kw_end: usize) -> Option<usize> {
        let scan = self.scan.clone();
        let bytes = scan.as_bytes();
        let mut p = skip_ws_and_comments(bytes, kw_end);

        let mut space = AddrSpace::Private;
        let mut explicit_access: Option<AccessMode> = None;
        if p < bytes.len() && bytes[p] == b'<' {
            let close = find_matching_angle(&scan, p)?;
            let inner = &scan[p + 1..close];
            let parts: Vec<String> = split_top_level_args(inner)
                .into_iter()
                .filter(|s| !s.is_empty())
                .collect();
            if let Some(sp) = parts.first().and_then(|s| parse_addr_space(s)) {
                space = sp;
            }
            if parts.len() >= 2 {
                explicit_access = parse_access_mode(&parts[1]);
            }
            p = skip_ws_and_comments(bytes, close + 1);
        }

        let (var_name, name_end) = read_ident(&scan, p)?;
        let var_name = var_name.to_string();
        p = skip_ws_and_comments(bytes, name_end);
        let semi = find_statement_semi(&scan, p)?;
        if p >= bytes.len() || bytes[p] != b':' {
            return Some(semi + 1);
        }

        let ty_start = skip_ws_and_comments(bytes, p + 1);
        let ty_end = find_type_end(&scan, ty_start, semi);
        let ty_str = scan[ty_start..ty_end].trim().to_string();
        let resolved = match self.env.resolve_type(&ty_str, 0) {
            Ok(t) => t,
            Err(msg) => {
                if ty_str.contains("buffer") {
                    self.err(ty_start, ty_end - ty_start, msg);
                }
                return Some(semi + 1);
            }
        };

        let ResolvedType::Buffer(spec) = resolved else {
            if self.env.type_contains_buffer(&resolved) {
                self.err(
                    ty_start,
                    ty_end - ty_start,
                    "buffer type cannot be nested inside another type",
                );
            }
            return Some(semi + 1);
        };

        let access = explicit_access.unwrap_or_else(|| default_access_mode(space));
        match space {
            AddrSpace::Storage => {
                if access == AccessMode::Write {
                    self.err(decl_start, semi - decl_start, "invalid storage access mode");
                }
                if matches!(spec, BufferSpec::SizedOverride { .. }) {
                    self.err(
                        ty_start,
                        ty_end - ty_start,
                        "storage buffer size must be a const-expression",
                    );
                }
            }
            AddrSpace::Uniform => match &spec {
                BufferSpec::Unsized => {
                    self.err(
                        ty_start,
                        ty_end - ty_start,
                        "uniform buffer must have a fixed const size",
                    );
                }
                BufferSpec::SizedOverride { .. } => {
                    self.err(
                        ty_start,
                        ty_end - ty_start,
                        "uniform buffer size must be a const-expression",
                    );
                }
                BufferSpec::SizedConst(_) => {}
            },
            AddrSpace::Workgroup => {
                if matches!(spec, BufferSpec::Unsized) {
                    self.err(
                        ty_start,
                        ty_end - ty_start,
                        "workgroup buffer must have a fixed size",
                    );
                }
            }
            AddrSpace::Private | AddrSpace::Function | AddrSpace::Immediate => {
                self.err(
                    decl_start,
                    semi - decl_start,
                    "buffer variables are only allowed in storage, uniform, or workgroup address spaces",
                );
            }
        }

        if let (AddrSpace::Uniform, BufferSpec::SizedConst(n)) = (space, &spec) {
            let vec4s = n.div_ceil(16).max(1);
            self.helpers.uniform_bufs.insert(var_name.clone(), vec4s);
        }

        let storage_clamp = match (space, &spec) {
            (AddrSpace::Storage, BufferSpec::SizedConst(n)) => Some(n.div_ceil(4).max(1)),
            _ => None,
        };
        self.helpers.buf_clamps.insert(var_name.clone(), storage_clamp);
        self.module_buffers.insert(
            var_name.clone(),
            BufferVarInfo {
                name: var_name,
                space,
                access,
                spec,
                ty_span: (ty_start, ty_end),
            },
        );

        Some(semi + 1)
    }

    fn parse_fn_decl(
        &mut self,
        decl_start: usize,
        kw_end: usize,
        is_entry_point: bool,
    ) -> Option<usize> {
        let scan = self.scan.clone();
        let bytes = scan.as_bytes();
        let p = skip_ws_and_comments(bytes, kw_end);
        let (fn_name, name_end) = read_ident(&scan, p)?;
        let fn_name = fn_name.to_string();

        let open_paren = skip_ws_and_comments(bytes, name_end);
        if open_paren >= bytes.len() || bytes[open_paren] != b'(' {
            return None;
        }
        let close_paren = find_matching_delimiter(&scan, open_paren, b'(', b')')?;

        let mut cur = skip_ws_and_comments(bytes, close_paren + 1);
        let mut ret_ty_str = None;
        if cur + 1 < bytes.len() && bytes[cur] == b'-' && bytes[cur + 1] == b'>' {
            let ret_start = skip_ws_and_comments(bytes, cur + 2);
            let body_open = scan[ret_start..].find('{').map(|r| ret_start + r)?;
            let raw_ret = scan[ret_start..body_open].trim().to_string();
            let ret_type_only = strip_leading_attrs_str(&raw_ret);
            if let Ok(ret_resolved) = self.env.resolve_type(ret_type_only, 0) {
                if self.env.type_contains_buffer(&ret_resolved) {
                    self.err(
                        ret_start,
                        body_open - ret_start,
                        "function return type cannot be a buffer type",
                    );
                }
            }
            ret_ty_str = Some(raw_ret);
            cur = body_open;
        } else {
            cur = scan[cur..].find('{').map(|r| cur + r)?;
        }

        let body_open = cur;
        let body_close = find_matching_delimiter(&scan, body_open, b'{', b'}')?;

        let params_raw = &scan[open_paren + 1..close_paren];
        let mut params = Vec::new();
        let mut has_buffer_param = false;
        for raw in split_top_level_type_args(params_raw) {
            let raw = raw.trim();
            if raw.is_empty() {
                continue;
            }
            let Some(colon) = find_top_level_colon(raw) else {
                continue;
            };
            let lhs = raw[..colon].trim();
            let ty_str = raw[colon + 1..].trim().to_string();
            let (attrs, param_name) = split_param_attrs_and_name(lhs);
            let ty = match self.env.resolve_type(&ty_str, 0) {
                Ok(t) => t,
                Err(msg) => {
                    if ty_str.contains("buffer") {
                        self.err(open_paren, close_paren - open_paren, msg);
                    }
                    ResolvedType::Other(ty_str.clone())
                }
            };

            match &ty {
                ResolvedType::Buffer(_) => {
                    self.err(
                        open_paren,
                        close_paren - open_paren,
                        format!("function parameter `{param_name}` cannot have a non-pointer buffer type"),
                    );
                }
                ResolvedType::Ptr {
                    space,
                    pointee,
                    access,
                } => {
                    if let ResolvedType::Buffer(spec) = pointee.as_ref() {
                        has_buffer_param = true;
                        self.validate_buffer_ptr_type(
                            open_paren,
                            close_paren - open_paren,
                            *space,
                            *access,
                            spec,
                        );
                    } else if self.env.type_contains_buffer(pointee) {
                        self.err(
                            open_paren,
                            close_paren - open_paren,
                            "nested buffer type is not allowed in pointer parameter",
                        );
                    }
                }
                _ if self.env.type_contains_buffer(&ty) => {
                    self.err(
                        open_paren,
                        close_paren - open_paren,
                        "buffer type cannot be nested in parameter type",
                    );
                }
                _ => {}
            }

            if !self.env.f16_enabled && self.env.type_uses_f16(&ty) {
                self.err(
                    open_paren,
                    close_paren - open_paren,
                    format!(
                        "parameter `{param_name}` type `{ty_str}` uses `f16`, which requires `enable f16;`"
                    ),
                );
            }

            params.push(FnParamInfo {
                attrs,
                name: param_name,
                ty_str,
                ty,
            });
        }

        if !self.fns.contains_key(&fn_name) {
            self.fn_order.push(fn_name.clone());
        }
        self.fns.insert(
            fn_name.clone(),
            FnDeclInfo {
                decl_start,
                body_open,
                body_close,
                name: fn_name,
                is_entry_point,
                params,
                ret_ty_str,
                has_buffer_param,
            },
        );

        Some(body_close + 1)
    }

    fn is_fn_reachable(&self, fn_name: &str) -> bool {
        self.reachable_fns
            .as_ref()
            .is_none_or(|reachable| reachable.contains(fn_name))
    }

    fn is_buffer_reachable(&self, buf_name: &str) -> bool {
        self.reachable_buffers
            .as_ref()
            .is_none_or(|reachable| reachable.contains(buf_name))
    }

    fn compute_selected_reachability(&mut self) {
        let Some(ep_name) = self.selected_entry_point.clone() else {
            return;
        };

        let mut visited_fns: HashSet<String> = HashSet::new();
        let mut used_bufs: HashSet<String> = HashSet::new();
        let mut queue: VecDeque<String> = VecDeque::new();

        if self.fns.contains_key(&ep_name) {
            visited_fns.insert(ep_name.clone());
            queue.push_back(ep_name);
        }

        while let Some(fn_name) = queue.pop_front() {
            let Some(decl) = self.fns.get(&fn_name) else {
                continue;
            };
            let param_names: HashSet<String> =
                decl.params.iter().map(|p| p.name.clone()).collect();
            let mut local_scopes: Vec<HashSet<String>> = vec![param_names];
            let body = &self.scan[decl.body_open + 1..decl.body_close];

            self.scan_reachability_range(
                body,
                &mut local_scopes,
                &mut visited_fns,
                &mut used_bufs,
                &mut queue,
            );
        }

        self.reachable_fns = Some(visited_fns);
        self.reachable_buffers = Some(used_bufs);
    }

    fn scan_reachability_range(
        &self,
        body: &str,
        local_scopes: &mut Vec<HashSet<String>>,
        visited_fns: &mut HashSet<String>,
        used_bufs: &mut HashSet<String>,
        queue: &mut VecDeque<String>,
    ) {
        let bytes = body.as_bytes();
        let mut i = 0usize;
        let mut paren_depth = 0i32;
        let mut pending_decl: Option<String> = None;

        while i < bytes.len() {
            if bytes[i] == b'{' {
                if let Some(close) = find_matching_delimiter(body, i, b'{', b'}') {
                    local_scopes.push(HashSet::new());
                    self.scan_reachability_range(
                        &body[i + 1..close],
                        local_scopes,
                        visited_fns,
                        used_bufs,
                        queue,
                    );
                    local_scopes.pop();
                    i = close + 1;
                    continue;
                }
            }

            if bytes[i] == b'(' || bytes[i] == b'[' {
                paren_depth += 1;
                i += 1;
                continue;
            }

            if bytes[i] == b')' || bytes[i] == b']' {
                paren_depth = (paren_depth - 1).max(0);
                i += 1;
                continue;
            }

            if bytes[i] == b';' && paren_depth == 0 {
                if let Some(decl_name) = pending_decl.take() {
                    if let Some(top) = local_scopes.last_mut() {
                        top.insert(decl_name);
                    }
                }
                i += 1;
                continue;
            }

            if bytes[i].is_ascii_digit() {
                i += 1;
                while i < bytes.len()
                    && (bytes[i].is_ascii_alphanumeric() || bytes[i] == b'.' || bytes[i] == b'_')
                {
                    if matches!(bytes[i], b'e' | b'E' | b'p' | b'P')
                        && i + 1 < bytes.len()
                        && matches!(bytes[i + 1], b'+' | b'-')
                    {
                        i += 2;
                        continue;
                    }
                    i += 1;
                }
                continue;
            }

            if let Some((ident, ident_end)) = read_ident(body, i) {
                let prev_non_ws = body[..i].trim_end().as_bytes().last().copied();
                let is_member = prev_non_ws == Some(b'.');

                if !is_member {
                    if ident == "for" && paren_depth == 0 {
                        let open_paren = skip_ws_and_comments(bytes, ident_end);
                        if open_paren < bytes.len() && bytes[open_paren] == b'(' {
                            if let Some(close_paren) =
                                find_matching_delimiter(body, open_paren, b'(', b')')
                            {
                                let open_brace = skip_ws_and_comments(bytes, close_paren + 1);
                                if open_brace < bytes.len() && bytes[open_brace] == b'{' {
                                    if let Some(close_brace) =
                                        find_matching_delimiter(body, open_brace, b'{', b'}')
                                    {
                                        local_scopes.push(HashSet::new());
                                        self.scan_reachability_range(
                                            &body[open_paren + 1..close_paren],
                                            local_scopes,
                                            visited_fns,
                                            used_bufs,
                                            queue,
                                        );
                                        self.scan_reachability_range(
                                            &body[open_brace + 1..close_brace],
                                            local_scopes,
                                            visited_fns,
                                            used_bufs,
                                            queue,
                                        );
                                        local_scopes.pop();
                                        i = close_brace + 1;
                                        continue;
                                    }
                                }
                            }
                        }
                    }

                    if matches!(ident, "let" | "var" | "const") && paren_depth == 0 {
                        let mut p = skip_ws_and_comments(bytes, ident_end);
                        if ident == "var" && p < bytes.len() && bytes[p] == b'<' {
                            if let Some(close) = find_matching_angle(body, p) {
                                p = skip_ws_and_comments(bytes, close + 1);
                            }
                        }
                        if let Some((decl_name, decl_end)) = read_ident(body, p) {
                            pending_decl = Some(decl_name.to_string());
                            i = decl_end;
                            continue;
                        }
                    }

                    let is_shadowed = local_scopes.iter().any(|s| s.contains(ident));
                    let next_non_ws = skip_ws_and_comments(bytes, ident_end);
                    let is_call = next_non_ws < bytes.len() && bytes[next_non_ws] == b'(';

                    if is_call
                        && !is_shadowed
                        && self.fns.contains_key(ident)
                        && visited_fns.insert(ident.to_string())
                    {
                        queue.push_back(ident.to_string());
                    }

                    if !is_call
                        && !is_shadowed
                        && self.module_buffers.contains_key(ident)
                    {
                        used_bufs.insert(ident.to_string());
                    }
                }

                i = ident_end;
                continue;
            }

            i = next_char_pos(body, i);
        }
    }

    fn validate_and_resolve_override_buffers(&mut self) {
        if self.bake_constants.is_none() {
            return;
        }

        self.env.eval.constants = self.bake_constants;

        let mut buf_names: Vec<String> = self.module_buffers.keys().cloned().collect();
        buf_names.sort();

        for name in buf_names {
            if !self.is_buffer_reachable(&name) {
                continue;
            }
            let Some((expr, ty_span)) =
                self.module_buffers.get(&name).and_then(|bv| match &bv.spec {
                    BufferSpec::SizedOverride { expr, .. } => Some((expr.clone(), bv.ty_span)),
                    _ => None,
                })
            else {
                continue;
            };

            match self.env.eval.eval_expr(&expr, 0) {
                IntEval::Override { val: Some(n), .. } => {
                    if let Err(msg) = self.env.validate_override_buffer_size(n) {
                        self.err(ty_span.0, ty_span.1.saturating_sub(ty_span.0), msg);
                    } else if let Some(bv) = self.module_buffers.get_mut(&name) {
                        if let BufferSpec::SizedOverride { resolved, .. } = &mut bv.spec {
                            *resolved = Some(n);
                        }
                    }
                }
                IntEval::TypeError(msg) => {
                    self.err(
                        ty_span.0,
                        ty_span.1.saturating_sub(ty_span.0),
                        format!("invalid buffer size `{expr}`: {msg}"),
                    );
                }
                _ => {}
            }
        }

        let fn_names = self.fn_order.clone();
        for fn_name in fn_names {
            if !self.is_fn_reachable(&fn_name) {
                continue;
            }
            let Some((decl_start, name_len, param_exprs)) = self.fns.get(&fn_name).map(|decl| {
                let exprs: Vec<(usize, String)> = decl
                    .params
                    .iter()
                    .enumerate()
                    .filter_map(|(idx, p)| {
                        if let ResolvedType::Ptr { pointee, .. } = &p.ty {
                            if let ResolvedType::Buffer(BufferSpec::SizedOverride {
                                expr, ..
                            }) = pointee.as_ref()
                            {
                                return Some((idx, expr.clone()));
                            }
                        }
                        None
                    })
                    .collect();
                (decl.decl_start, decl.name.len(), exprs)
            }) else {
                continue;
            };

            for (idx, expr) in param_exprs {
                match self.env.eval.eval_expr(&expr, 0) {
                    IntEval::Override { val: Some(n), .. } => {
                        if let Err(msg) = self.env.validate_override_buffer_size(n) {
                            self.err(decl_start, name_len, msg);
                        } else if let Some(decl) = self.fns.get_mut(&fn_name) {
                            if let ResolvedType::Ptr { pointee, .. } = &mut decl.params[idx].ty {
                                if let ResolvedType::Buffer(BufferSpec::SizedOverride {
                                    resolved,
                                    ..
                                }) = pointee.as_mut()
                                {
                                    *resolved = Some(n);
                                }
                            }
                        }
                    }
                    IntEval::TypeError(msg) => {
                        self.err(
                            decl_start,
                            name_len,
                            format!("invalid buffer size `{expr}`: {msg}"),
                        );
                    }
                    _ => {}
                }
            }
        }

        self.env.eval.constants = None;
    }

    fn lower_all_functions(&mut self) {
        let fn_names = self.fn_order.clone();

        // Pass 1: lower non-buffer-parameter functions so every reachable buffer-parameter
        // callee is specialized and recorded in `self.specialized_fn_names`.
        // When an entry point is selected, lower reachable functions first so any shared
        // specialization is validated with bake constants before unreachable callers run.
        let ordered_fns: Vec<String> = if self.selected_entry_point.is_some() {
            let mut ordered = Vec::with_capacity(fn_names.len());
            for fn_name in &fn_names {
                if self.is_fn_reachable(fn_name) {
                    ordered.push(fn_name.clone());
                }
            }
            for fn_name in &fn_names {
                if !self.is_fn_reachable(fn_name) {
                    ordered.push(fn_name.clone());
                }
            }
            ordered
        } else {
            fn_names.clone()
        };

        for fn_name in &ordered_fns {
            let Some(decl) = self.fns.get(fn_name).cloned() else {
                continue;
            };
            if decl.has_buffer_param {
                continue;
            }

            self.env.eval.constants = if self.is_fn_reachable(fn_name) {
                self.bake_constants
            } else {
                None
            };

            let mut scope: Vec<HashMap<String, LocalBinding>> = vec![HashMap::new()];
            for param in &decl.params {
                scope[0].insert(param.name.clone(), LocalBinding::Shadowed);
            }
            let body = self.scan[decl.body_open + 1..decl.body_close].to_string();
            let lowered_body =
                self.lower_block_stmts(&body, decl.body_open + 1, fn_name, &mut scope, false);
            if lowered_body != body {
                self.replacements
                    .push((decl.body_open + 1, decl.body_close, lowered_body));
            }
        }

        // Pass 2: validate all buffer-parameter functions against their declared buffer specs
        // and blank their original declarations. Uncalled functions get a dead validation helper
        // so Naga still typechecks all non-buffer statements and return types.
        for fn_name in &fn_names {
            let Some(decl) = self.fns.get(fn_name).cloned() else {
                continue;
            };
            if !decl.has_buffer_param {
                continue;
            }

            self.env.eval.constants = if self.is_fn_reachable(fn_name) {
                self.bake_constants
            } else {
                None
            };

            let emit_dead_validate = !self.specialized_fn_names.contains(fn_name);
            let mut scope: Vec<HashMap<String, LocalBinding>> = vec![HashMap::new()];
            let mut kept_params: Vec<String> = Vec::new();

            for param in &decl.params {
                match &param.ty {
                    ResolvedType::Ptr {
                        space,
                        pointee,
                        access,
                    } => {
                        if let ResolvedType::Buffer(spec) = pointee.as_ref() {
                            scope[0].insert(
                                param.name.clone(),
                                LocalBinding::BufferPtr(BufferBinding {
                                    root_var: format!("__param_{}", param.name),
                                    space: *space,
                                    access: *access,
                                    spec: spec.clone(),
                                    declared_spec: spec.clone(),
                                }),
                            );
                        } else if matches!(
                            space,
                            AddrSpace::Storage | AddrSpace::Uniform | AddrSpace::Workgroup
                        ) {
                            let len = if !self.env.has_fixed_footprint(pointee) {
                                Some(ViewLen::Expr("0u".to_string()))
                            } else {
                                None
                            };
                            scope[0].insert(
                                param.name.clone(),
                                LocalBinding::ViewPtr(ViewBinding {
                                    root_var: format!("__param_{}", param.name),
                                    space: *space,
                                    access: *access,
                                    ty: (**pointee).clone(),
                                    off_expr: "0u".to_string(),
                                    len,
                                }),
                            );
                        } else {
                            if emit_dead_validate {
                                let prefix = if param.attrs.is_empty() {
                                    String::new()
                                } else {
                                    format!("{} ", param.attrs)
                                };
                                kept_params.push(format!("{prefix}{} : {}", param.name, param.ty_str));
                            }
                            scope[0].insert(param.name.clone(), LocalBinding::Shadowed);
                        }
                    }
                    _ => {
                        if emit_dead_validate {
                            let prefix = if param.attrs.is_empty() {
                                String::new()
                            } else {
                                format!("{} ", param.attrs)
                            };
                            kept_params.push(format!("{prefix}{} : {}", param.name, param.ty_str));
                        }
                        scope[0].insert(param.name.clone(), LocalBinding::Shadowed);
                    }
                }
            }

            let body = self.scan[decl.body_open + 1..decl.body_close].to_string();
            let prev_emit = self.emit_validate_stubs;
            self.emit_validate_stubs = emit_dead_validate;
            let lowered_body =
                self.lower_block_stmts(&body, decl.body_open + 1, fn_name, &mut scope, true);
            self.emit_validate_stubs = prev_emit;

            if emit_dead_validate {
                let ret_part = match &decl.ret_ty_str {
                    Some(r) => format!(" -> {}", strip_leading_attrs_str(r)),
                    None => String::new(),
                };
                let def = format!(
                    "fn _pe_bv_validate_{fn_name}({}){ret_part} {{{lowered_body}}}",
                    kept_params.join(", ")
                );
                self.clone_defs.push(def);
            }

            // Blank out the unspecialized buffer-parameter function; specialized clones remain.
            self.replacements
                .push((decl.decl_start, decl.body_close + 1, String::new()));
        }

        self.env.eval.constants = self.bake_constants;
    }

    fn eval_scoped_int(
        &self,
        expr: &str,
        scopes: &[HashMap<String, LocalBinding>],
    ) -> IntEval {
        self.env.eval.eval_expr_scoped(expr, scopes, 0)
    }

    fn lookup_buffer_binding(
        &self,
        name: &str,
        scopes: &[HashMap<String, LocalBinding>],
    ) -> Option<BufferBinding> {
        for scope in scopes.iter().rev() {
            if let Some(b) = scope.get(name) {
                return match b {
                    LocalBinding::BufferPtr(bb) => Some(bb.clone()),
                    LocalBinding::ViewPtr(_)
                    | LocalBinding::LocalConst(_)
                    | LocalBinding::Shadowed => None,
                };
            }
        }
        None
    }

    fn lookup_view_binding(
        &self,
        name: &str,
        scopes: &[HashMap<String, LocalBinding>],
    ) -> Option<ViewBinding> {
        for scope in scopes.iter().rev() {
            if let Some(b) = scope.get(name) {
                return match b {
                    LocalBinding::ViewPtr(vb) => Some(vb.clone()),
                    LocalBinding::BufferPtr(_)
                    | LocalBinding::LocalConst(_)
                    | LocalBinding::Shadowed => None,
                };
            }
        }
        None
    }

    fn is_shadowed_local(&self, name: &str, scopes: &[HashMap<String, LocalBinding>]) -> bool {
        scopes.iter().rev().any(|s| s.contains_key(name))
    }

    fn resolve_buffer_ptr_arg(
        &self,
        expr: &str,
        scopes: &[HashMap<String, LocalBinding>],
    ) -> Option<BufferBinding> {
        let s = trim_outer_parens(expr.trim());
        if let Some(rest) = s.strip_prefix('&') {
            let target = trim_outer_parens(rest.trim());
            if is_plain_ident(target) && !self.is_shadowed_local(target, scopes) {
                if let Some(bv) = self.module_buffers.get(target) {
                    return Some(BufferBinding {
                        root_var: bv.name.clone(),
                        space: bv.space,
                        access: bv.access,
                        spec: bv.spec.clone(),
                        declared_spec: bv.spec.clone(),
                    });
                }
            }
            if let Some(inner) = target.strip_prefix('*') {
                return self.resolve_buffer_ptr_arg(inner, scopes);
            }
            return None;
        }
        if is_plain_ident(s) {
            return self.lookup_buffer_binding(s, scopes);
        }
        None
    }

    fn lower_block_stmts(
        &mut self,
        body: &str,
        base_offset: usize,
        cur_fn: &str,
        scopes: &mut Vec<HashMap<String, LocalBinding>>,
        validate_only: bool,
    ) -> String {
        let mut out = String::with_capacity(body.len());
        let bytes = body.as_bytes();
        let mut pos = 0usize;

        while pos < bytes.len() {
            let ws_start = pos;
            pos = skip_ws_and_comments(bytes, pos);
            out.push_str(&body[ws_start..pos]);
            if pos >= bytes.len() {
                break;
            }

            if bytes[pos] == b';' {
                out.push(';');
                pos += 1;
                continue;
            }

            if bytes[pos] == b'{' {
                let Some(close) = find_matching_delimiter(body, pos, b'{', b'}') else {
                    out.push_str(&body[pos..]);
                    break;
                };
                scopes.push(HashMap::new());
                let inner = self.lower_block_stmts(
                    &body[pos + 1..close],
                    base_offset + pos + 1,
                    cur_fn,
                    scopes,
                    validate_only,
                );
                scopes.pop();
                out.push('{');
                out.push_str(&inner);
                out.push('}');
                pos = close + 1;
                continue;
            }

            if let Some((kw, kw_end)) = read_ident(body, pos) {
                match kw {
                    "if" | "while" => {
                        if let Some((stmt_out, next_pos)) = self.lower_cond_block_stmt(
                            body,
                            pos,
                            kw_end,
                            base_offset,
                            cur_fn,
                            scopes,
                            validate_only,
                        ) {
                            out.push_str(&stmt_out);
                            pos = next_pos;
                            continue;
                        }
                    }
                    "else" => {
                        out.push_str("else");
                        pos = kw_end;
                        continue;
                    }
                    "for" => {
                        if let Some((stmt_out, next_pos)) = self.lower_for_stmt(
                            body,
                            pos,
                            kw_end,
                            base_offset,
                            cur_fn,
                            scopes,
                            validate_only,
                        ) {
                            out.push_str(&stmt_out);
                            pos = next_pos;
                            continue;
                        }
                    }
                    "loop" | "continuing" => {
                        let open = skip_ws_and_comments(bytes, kw_end);
                        if open < bytes.len() && bytes[open] == b'{' {
                            if let Some(close) = find_matching_delimiter(body, open, b'{', b'}') {
                                scopes.push(HashMap::new());
                                let inner = self.lower_block_stmts(
                                    &body[open + 1..close],
                                    base_offset + open + 1,
                                    cur_fn,
                                    scopes,
                                    validate_only,
                                );
                                scopes.pop();
                                out.push_str(&body[pos..open + 1]);
                                out.push_str(&inner);
                                out.push('}');
                                pos = close + 1;
                                continue;
                            }
                        }
                    }
                    "switch" => {
                        if let Some((stmt_out, next_pos)) = self.lower_switch_stmt(
                            body,
                            pos,
                            kw_end,
                            base_offset,
                            cur_fn,
                            scopes,
                            validate_only,
                        ) {
                            out.push_str(&stmt_out);
                            pos = next_pos;
                            continue;
                        }
                    }
                    "case" | "default" => {
                        if let Some(colon) = find_top_level_char_before(body, kw_end, b':', b'{') {
                            let header = &body[pos..colon + 1];
                            let after = skip_ws_and_comments(bytes, colon + 1);
                            if after < bytes.len() && bytes[after] == b'{' {
                                if let Some(close) =
                                    find_matching_delimiter(body, after, b'{', b'}')
                                {
                                    scopes.push(HashMap::new());
                                    let inner = self.lower_block_stmts(
                                        &body[after + 1..close],
                                        base_offset + after + 1,
                                        cur_fn,
                                        scopes,
                                        validate_only,
                                    );
                                    scopes.pop();
                                    out.push_str(header);
                                    out.push_str(&body[colon + 1..after + 1]);
                                    out.push_str(&inner);
                                    out.push('}');
                                    pos = close + 1;
                                    continue;
                                }
                            }
                        } else {
                            let after = skip_ws_and_comments(bytes, kw_end);
                            if let Some(open) = body[after..].find('{').map(|r| after + r) {
                                if let Some(close) = find_matching_delimiter(body, open, b'{', b'}')
                                {
                                    scopes.push(HashMap::new());
                                    let inner = self.lower_block_stmts(
                                        &body[open + 1..close],
                                        base_offset + open + 1,
                                        cur_fn,
                                        scopes,
                                        validate_only,
                                    );
                                    scopes.pop();
                                    out.push_str(&body[pos..open + 1]);
                                    out.push_str(&inner);
                                    out.push('}');
                                    pos = close + 1;
                                    continue;
                                }
                            }
                        }
                    }
                    _ => {}
                }
            }

            let Some(semi) = find_statement_semi(body, pos) else {
                out.push_str(&body[pos..]);
                break;
            };
            let stmt = body[pos..semi].trim();
            let lowered = self.lower_simple_stmt(
                stmt,
                base_offset + pos,
                cur_fn,
                scopes,
                validate_only,
            );
            out.push_str(&lowered);
            pos = semi + 1;
        }

        out
    }

    #[allow(clippy::too_many_arguments)]
    fn lower_cond_block_stmt(
        &mut self,
        body: &str,
        kw_start: usize,
        kw_end: usize,
        base_offset: usize,
        cur_fn: &str,
        scopes: &mut Vec<HashMap<String, LocalBinding>>,
        validate_only: bool,
    ) -> Option<(String, usize)> {
        let open = find_top_level_brace(body, kw_end)?;
        let close = find_matching_delimiter(body, open, b'{', b'}')?;
        let cond_raw = body[kw_end..open].trim();
        let lowered_cond = self.lower_rvalue_expr(
            cond_raw,
            base_offset + kw_end,
            cur_fn,
            scopes,
            validate_only,
        );
        scopes.push(HashMap::new());
        let inner = self.lower_block_stmts(
            &body[open + 1..close],
            base_offset + open + 1,
            cur_fn,
            scopes,
            validate_only,
        );
        scopes.pop();
        let kw = &body[kw_start..kw_end];
        Some((format!("{kw} ({lowered_cond}) {{{inner}}}"), close + 1))
    }

    #[allow(clippy::too_many_arguments)]
    fn lower_for_stmt(
        &mut self,
        body: &str,
        _kw_start: usize,
        kw_end: usize,
        base_offset: usize,
        cur_fn: &str,
        scopes: &mut Vec<HashMap<String, LocalBinding>>,
        validate_only: bool,
    ) -> Option<(String, usize)> {
        let bytes = body.as_bytes();
        let open_paren = skip_ws_and_comments(bytes, kw_end);
        if open_paren >= bytes.len() || bytes[open_paren] != b'(' {
            return None;
        }
        let close_paren = find_matching_delimiter(body, open_paren, b'(', b')')?;
        let open_brace = skip_ws_and_comments(bytes, close_paren + 1);
        if open_brace >= bytes.len() || bytes[open_brace] != b'{' {
            return None;
        }
        let close_brace = find_matching_delimiter(body, open_brace, b'{', b'}')?;

        let header = &body[open_paren + 1..close_paren];
        let parts = split_top_level_semis(header);
        if parts.len() != 3 {
            return None;
        }

        scopes.push(HashMap::new());
        let init_str = if parts[0].trim().is_empty() {
            String::new()
        } else {
            let lowered = self.lower_simple_stmt(
                parts[0].trim(),
                base_offset + open_paren + 1,
                cur_fn,
                scopes,
                validate_only,
            );
            lowered.trim_end_matches(';').trim().to_string()
        };
        let cond_str = if parts[1].trim().is_empty() {
            String::new()
        } else {
            self.lower_rvalue_expr(
                parts[1].trim(),
                base_offset + open_paren + 1,
                cur_fn,
                scopes,
                validate_only,
            )
        };
        let upd_str = if parts[2].trim().is_empty() {
            String::new()
        } else {
            let lowered = self.lower_simple_stmt(
                parts[2].trim(),
                base_offset + open_paren + 1,
                cur_fn,
                scopes,
                validate_only,
            );
            lowered.trim_end_matches(';').trim().to_string()
        };

        let inner = self.lower_block_stmts(
            &body[open_brace + 1..close_brace],
            base_offset + open_brace + 1,
            cur_fn,
            scopes,
            validate_only,
        );
        scopes.pop();

        let needs_loop_desugar = |s: &str| -> bool {
            s.starts_with('{') || s.contains(';')
        };

        if needs_loop_desugar(&init_str) || needs_loop_desugar(&upd_str) {
            let as_stmt = |s: &str| -> String {
                let t = s.trim();
                if t.is_empty() {
                    String::new()
                } else if t.ends_with('}') || t.ends_with(';') {
                    t.to_string()
                } else {
                    format!("{t};")
                }
            };

            let init_part = as_stmt(&init_str);
            let cond_part = if cond_str.is_empty() {
                String::new()
            } else {
                format!("if (!({cond_str})) {{ break; }} ")
            };
            let upd_part = as_stmt(&upd_str);
            let cont_part = if upd_part.is_empty() {
                String::new()
            } else {
                format!(" continuing {{ {upd_part} }}")
            };

            return Some((
                format!("{{ {init_part} loop {{ {cond_part}{inner}{cont_part} }} }}"),
                close_brace + 1,
            ));
        }

        Some((
            format!("for ({init_str}; {cond_str}; {upd_str}) {{{inner}}}"),
            close_brace + 1,
        ))
    }

    #[allow(clippy::too_many_arguments)]
    fn lower_switch_stmt(
        &mut self,
        body: &str,
        _kw_start: usize,
        kw_end: usize,
        base_offset: usize,
        cur_fn: &str,
        scopes: &mut Vec<HashMap<String, LocalBinding>>,
        validate_only: bool,
    ) -> Option<(String, usize)> {
        let open = find_top_level_brace(body, kw_end)?;
        let close = find_matching_delimiter(body, open, b'{', b'}')?;
        let sel = self.lower_rvalue_expr(
            body[kw_end..open].trim(),
            base_offset + kw_end,
            cur_fn,
            scopes,
            validate_only,
        );
        let inner = self.lower_block_stmts(
            &body[open + 1..close],
            base_offset + open + 1,
            cur_fn,
            scopes,
            validate_only,
        );
        Some((format!("switch ({sel}) {{{inner}}}"), close + 1))
    }

    fn lower_simple_stmt(
        &mut self,
        stmt: &str,
        offset: usize,
        cur_fn: &str,
        scopes: &mut Vec<HashMap<String, LocalBinding>>,
        validate_only: bool,
    ) -> String {
        if stmt.is_empty() {
            return ";".to_string();
        }

        if let Some((kw, kw_end)) = read_ident(stmt, 0) {
            match kw {
                "let" => {
                    return self.lower_let_stmt(stmt, kw_end, offset, cur_fn, scopes, validate_only);
                }
                "var" => {
                    return self.lower_var_stmt(stmt, kw_end, offset, cur_fn, scopes, validate_only);
                }
                "const" => {
                    if let Some((name, ty, rhs, _)) =
                        parse_const_decl(&format!("{stmt};"), kw_end)
                    {
                        let evaluated = self.env.eval.eval_scalar_scoped(&rhs, scopes, 0);
                        let coerced = coerce_const_scalar(ty.as_deref(), evaluated);
                        if let Some(top) = scopes.last_mut() {
                            top.insert(name, LocalBinding::LocalConst(coerced));
                        }
                    }
                    return format!("{stmt};");
                }
                "return" => {
                    let expr = stmt[kw_end..].trim();
                    if expr.is_empty() {
                        return "return;".to_string();
                    }
                    let lowered =
                        self.lower_rvalue_expr(expr, offset + kw_end, cur_fn, scopes, validate_only);
                    return format!("return {lowered};");
                }
                "break" => {
                    let rest = stmt[kw_end..].trim();
                    if let Some(cond) = rest.strip_prefix("if") {
                        let cond = cond.trim();
                        let lowered = self.lower_rvalue_expr(
                            cond,
                            offset + kw_end,
                            cur_fn,
                            scopes,
                            validate_only,
                        );
                        return format!("break if {lowered};");
                    }
                    return format!("{stmt};");
                }
                "continue" | "discard" => {
                    return format!("{stmt};");
                }
                _ => {}
            }
        }

        // Check for increment / decrement (`lhs++` / `lhs--`).
        if let Some(lhs) = stmt.strip_suffix("++").or_else(|| stmt.strip_suffix("--")) {
            let is_inc = stmt.ends_with("++");
            let lhs_trimmed = lhs.trim();
            let err_before = self.errors.len();
            if let Some(access) =
                self.try_resolve_view_access(lhs_trimmed, offset, cur_fn, scopes, validate_only)
            {
                return self.emit_view_inc_dec(&access, is_inc, offset, validate_only);
            }
            if self.errors.len() > err_before {
                return ";".to_string();
            }
            let lowered_lhs =
                self.lower_rvalue_expr(lhs_trimmed, offset, cur_fn, scopes, validate_only);
            let op = if is_inc { "++" } else { "--" };
            return format!("{lowered_lhs}{op};");
        }

        // Check for assignment / compound assignment.
        if let Some((lhs_raw, op, rhs_raw)) = split_assignment(stmt) {
            let lhs = lhs_raw.trim();
            let rhs = rhs_raw.trim();

            if lhs == "_" && op == "=" {
                return self.lower_phony_assign(rhs, offset, cur_fn, scopes, validate_only);
            }

            let err_before = self.errors.len();
            if let Some(access) =
                self.try_resolve_view_access(lhs, offset, cur_fn, scopes, validate_only)
            {
                let lowered_rhs =
                    self.lower_rvalue_expr(rhs, offset, cur_fn, scopes, validate_only);
                return self.emit_view_store(&access, op, &lowered_rhs, offset, validate_only);
            }
            if self.errors.len() > err_before {
                return ";".to_string();
            }

            let lowered_lhs = self.lower_rvalue_expr(lhs, offset, cur_fn, scopes, validate_only);
            let lowered_rhs = self.lower_rvalue_expr(rhs, offset, cur_fn, scopes, validate_only);
            return format!("{lowered_lhs} {op} {lowered_rhs};");
        }

        // Bare expression statement: check @must_use on bufferLength / bufferView / bufferArrayView.
        let trimmed = trim_outer_parens(stmt);
        if is_top_level_call_named(trimmed, "bufferLength")
            || is_top_level_template_call_named(trimmed, "bufferView")
            || is_top_level_template_call_named(trimmed, "bufferArrayView")
        {
            self.err(
                offset,
                stmt.len(),
                "return value of @must_use buffer built-in function must be used",
            );
            return ";".to_string();
        }

        let lowered = self.lower_rvalue_expr(stmt, offset, cur_fn, scopes, validate_only);
        format!("{lowered};")
    }

    fn lower_phony_assign(
        &mut self,
        rhs: &str,
        offset: usize,
        cur_fn: &str,
        scopes: &mut Vec<HashMap<String, LocalBinding>>,
        validate_only: bool,
    ) -> String {
        if let Some(bb) = self.resolve_buffer_ptr_arg(rhs, scopes) {
            self.record_buf_ref(cur_fn, &bb.root_var);
            if validate_only {
                return ";".to_string();
            }
            return format!("_ = &{};", bb.root_var);
        }

        if let Some(view) =
            self.try_parse_view_expr(rhs, offset, cur_fn, scopes, validate_only)
        {
            if validate_only {
                if !self.emit_validate_stubs {
                    return ";".to_string();
                }
                return match view.len {
                    Some(ViewLen::Expr(len)) => format!("_ = {}; _ = {len};", view.off_expr),
                    Some(ViewLen::Remaining { .. }) | None => format!("_ = {};", view.off_expr),
                };
            }
            return match view.len {
                Some(ViewLen::Expr(len)) => format!("_ = {}; _ = {len};", view.off_expr),
                Some(ViewLen::Remaining { buf_len }) => {
                    format!("_ = {}; _ = {buf_len};", view.off_expr)
                }
                None => format!("_ = {};", view.off_expr),
            };
        }

        let lowered = self.lower_rvalue_expr(rhs, offset, cur_fn, scopes, validate_only);
        format!("_ = {lowered};")
    }

    fn lower_let_stmt(
        &mut self,
        stmt: &str,
        kw_end: usize,
        offset: usize,
        cur_fn: &str,
        scopes: &mut Vec<HashMap<String, LocalBinding>>,
        validate_only: bool,
    ) -> String {
        let rest = &stmt[kw_end..];
        let Some(eq_pos) = find_top_level_assign_eq(rest) else {
            return format!("{stmt};");
        };
        let lhs = rest[..eq_pos].trim();
        let rhs = rest[eq_pos + 1..].trim();

        let (var_name, declared_ty_str) = if let Some(colon) = find_top_level_colon(lhs) {
            (lhs[..colon].trim(), Some(lhs[colon + 1..].trim()))
        } else {
            (lhs, None)
        };

        let (declared_ty, declared_ty_err) = match declared_ty_str {
            Some(ty_s) => match self.env.resolve_type(ty_s, 0) {
                Ok(t) => (Some(t), None),
                Err(msg) => {
                    if ty_s.contains("buffer") {
                        self.err(offset, stmt.len(), msg);
                        (None, None)
                    } else {
                        (None, Some(msg))
                    }
                }
            },
            None => (None, None),
        };

        if let Some(ResolvedType::Buffer(_)) = &declared_ty {
            self.err(
                offset,
                stmt.len(),
                "cannot declare a `let` binding with a buffer type",
            );
            return ";".to_string();
        }

        if let Some(decl) = &declared_ty {
            if !self.env.f16_enabled && self.env.type_uses_f16(decl) {
                self.err(
                    offset,
                    stmt.len(),
                    format!(
                        "declared type `{}` uses `f16`, which requires `enable f16;`",
                        declared_ty_str.unwrap_or("")
                    ),
                );
                return ";".to_string();
            }
        }

        // Reject `let x = b;` where `b` is a bare buffer variable.
        let rhs_trimmed = trim_outer_parens(rhs);
        if is_plain_ident(rhs_trimmed)
            && !self.is_shadowed_local(rhs_trimmed, scopes)
            && self.module_buffers.contains_key(rhs_trimmed)
        {
            self.err(
                offset,
                stmt.len(),
                format!("expression cannot evaluate to buffer type `{rhs_trimmed}`"),
            );
            return ";".to_string();
        }

        // Case 1: `let p [: ptr<AS, buffer[<N>][, AM]>] = &b;` (buffer pointer binding).
        if let Some(bb) = self.resolve_buffer_ptr_arg(rhs, scopes) {
            let effective = bb;
            if let Some(msg) = declared_ty_err {
                self.err(offset, stmt.len(), msg);
            } else if let Some(decl) = &declared_ty {
                match decl {
                    ResolvedType::Ptr {
                        space,
                        pointee,
                        access,
                    } => {
                        if let ResolvedType::Buffer(param_spec) = pointee.as_ref() {
                            self.validate_buffer_ptr_type(
                                offset,
                                stmt.len(),
                                *space,
                                *access,
                                param_spec,
                            );
                            if *space != effective.space
                                || *access != effective.access
                                || !buffer_specs_equal(&effective.declared_spec, param_spec)
                            {
                                self.err(
                                    offset,
                                    stmt.len(),
                                    "buffer pointer `let` type does not match initializer",
                                );
                            }
                        } else {
                            self.err(
                                offset,
                                stmt.len(),
                                "pointer `let` type does not match buffer pointer initializer",
                            );
                        }
                    }
                    _ => {
                        self.err(
                            offset,
                            stmt.len(),
                            "non-pointer `let` type cannot be initialized from a buffer pointer",
                        );
                    }
                }
            }
            self.record_buf_ref(cur_fn, &effective.root_var);
            let touch = if validate_only {
                String::new()
            } else {
                format!("_ = &{};", effective.root_var)
            };
            if let Some(top) = scopes.last_mut() {
                top.insert(var_name.to_string(), LocalBinding::BufferPtr(effective));
            }
            return touch;
        }

        // Case 2: `let p [: ptr<AS, T[, AM]>] = bufferView<T>(...)` / `bufferArrayView<T>(...)` / `&(*view)...` / `q`.
        if let Some(view) =
            self.try_parse_view_expr(rhs, offset, cur_fn, scopes, validate_only)
        {
            if let Some(msg) = declared_ty_err {
                self.err(offset, stmt.len(), msg);
            } else if let Some(decl) = &declared_ty {
                match decl {
                    ResolvedType::Ptr {
                        space,
                        pointee,
                        access,
                    } => {
                        if *space != view.space
                            || *access != view.access
                            || !self.env.types_equal(pointee, &view.ty)
                        {
                            self.err(
                                offset,
                                stmt.len(),
                                "declared pointer type does not match buffer view return type",
                            );
                        }
                    }
                    _ => {
                        self.err(
                            offset,
                            stmt.len(),
                            "bufferView/bufferArrayView returns a pointer type",
                        );
                    }
                }
            }

            let off_name = self.next_temp(&format!("off_{var_name}"));
            let mut emitted = String::new();
            if !validate_only || self.emit_validate_stubs {
                emitted.push_str(&format!("let {off_name} : u32 = {};", view.off_expr));
            }
            let len_var = if let Some(view_len) = view.len {
                let len_name = self.next_temp(&format!("len_{var_name}"));
                if !validate_only {
                    let len_init = self.eval_view_len_expr(&view_len, &off_name);
                    emitted.push_str(&format!(" let {len_name} : u32 = {len_init};"));
                } else if self.emit_validate_stubs {
                    let len_init = match &view_len {
                        ViewLen::Expr(expr) => expr.clone(),
                        ViewLen::Remaining { .. } => "0u".to_string(),
                    };
                    emitted.push_str(&format!(" let {len_name} : u32 = {len_init};"));
                }
                Some(ViewLen::Expr(len_name))
            } else {
                None
            };
            if !validate_only {
                emitted.push_str(&format!(" _ = &{};", view.root_var));
            }

            if let Some(top) = scopes.last_mut() {
                top.insert(
                    var_name.to_string(),
                    LocalBinding::ViewPtr(ViewBinding {
                        root_var: view.root_var,
                        space: view.space,
                        access: view.access,
                        ty: view.ty,
                        off_expr: off_name,
                        len: len_var,
                    }),
                );
            }
            return emitted;
        }

        // Regular `let` binding.
        let lowered_rhs = self.lower_rvalue_expr(rhs, offset, cur_fn, scopes, validate_only);
        if let Some(top) = scopes.last_mut() {
            top.insert(var_name.to_string(), LocalBinding::Shadowed);
        }
        if let Some(ty_s) = declared_ty_str {
            format!("let {var_name} : {ty_s} = {lowered_rhs};")
        } else {
            format!("let {var_name} = {lowered_rhs};")
        }
    }

    fn lower_var_stmt(
        &mut self,
        stmt: &str,
        kw_end: usize,
        offset: usize,
        cur_fn: &str,
        scopes: &mut Vec<HashMap<String, LocalBinding>>,
        validate_only: bool,
    ) -> String {
        let bytes = stmt.as_bytes();
        let mut p = skip_ws_and_comments(bytes, kw_end);
        let prefix_end = if p < bytes.len() && bytes[p] == b'<' {
            if let Some(close) = find_matching_angle(stmt, p) {
                p = skip_ws_and_comments(bytes, close + 1);
                close + 1
            } else {
                kw_end
            }
        } else {
            kw_end
        };

        let Some((var_name, name_end)) = read_ident(stmt, p) else {
            return format!("{stmt};");
        };
        let rest = &stmt[name_end..];

        let (ty_part, init_part) = if let Some(eq) = find_top_level_assign_eq(rest) {
            (rest[..eq].trim(), Some(rest[eq + 1..].trim()))
        } else {
            (rest.trim(), None)
        };

        if let Some(ty_s) = ty_part.strip_prefix(':').map(str::trim) {
            match self.env.resolve_type(ty_s, 0) {
                Ok(resolved) if self.env.type_contains_buffer(&resolved) => {
                    self.err(
                        offset,
                        stmt.len(),
                        "buffer variables cannot be declared in function address space",
                    );
                    return ";".to_string();
                }
                Err(msg) if ty_s.contains("buffer") => {
                    self.err(offset, stmt.len(), msg);
                    return ";".to_string();
                }
                _ => {}
            }
        }

        if let Some(init) = init_part {
            let lowered_init = self.lower_rvalue_expr(init, offset, cur_fn, scopes, validate_only);
            if let Some(top) = scopes.last_mut() {
                top.insert(var_name.to_string(), LocalBinding::Shadowed);
            }
            let decl_prefix = &stmt[..name_end];
            if ty_part.is_empty() {
                format!("{decl_prefix} = {lowered_init};")
            } else {
                let _ = prefix_end;
                format!("{decl_prefix} {ty_part} = {lowered_init};")
            }
        } else {
            if let Some(top) = scopes.last_mut() {
                top.insert(var_name.to_string(), LocalBinding::Shadowed);
            }
            format!("{stmt};")
        }
    }

    fn try_parse_view_expr(
        &mut self,
        expr: &str,
        offset: usize,
        cur_fn: &str,
        scopes: &mut Vec<HashMap<String, LocalBinding>>,
        validate_only: bool,
    ) -> Option<ViewBinding> {
        let s = trim_outer_parens(expr.trim());

        // Direct `bufferView<T>(p, off)` or `bufferArrayView<T>(p, off, size)`.
        if let Some(vb) = self.try_parse_buffer_view_call(s, offset, cur_fn, scopes, validate_only)
        {
            return Some(vb);
        }

        // Existing view pointer identifier `p`.
        if is_plain_ident(s) {
            return self.lookup_view_binding(s, scopes);
        }

        // Address-of a view access: `&(*p)[i]`, `&(*p).b`, `&p.b`, `&(*bufferArrayView<...>(...))[i]`.
        if let Some(rest) = s.strip_prefix('&') {
            let target = trim_outer_parens(rest.trim());
            if let Some(access) =
                self.try_resolve_view_access(target, offset, cur_fn, scopes, validate_only)
            {
                if access.swizzle.is_some() || access.was_swizzled {
                    return None;
                }
                let off_expr = if let Some(chk) = access.offset_check_expr {
                    format!("(({}) + (({chk}) & 0u))", access.off_expr)
                } else {
                    access.off_expr
                };
                return Some(ViewBinding {
                    root_var: access.root_var,
                    space: access.space,
                    access: access.access,
                    ty: access.ty,
                    off_expr,
                    len: access.len,
                });
            }
        }

        None
    }

    fn try_parse_buffer_view_call(
        &mut self,
        s: &str,
        offset: usize,
        cur_fn: &str,
        scopes: &mut Vec<HashMap<String, LocalBinding>>,
        validate_only: bool,
    ) -> Option<ViewBinding> {
        let (is_array_view, rest) = if let Some(r) = s.strip_prefix("bufferArrayView") {
            (true, r)
        } else if let Some(r) = s.strip_prefix("bufferView") {
            (false, r)
        } else {
            return None;
        };

        let rest = rest.trim_start();
        if !rest.starts_with('<') {
            return None;
        }
        let Some(gt) = find_matching_angle(rest, 0) else {
            self.err(offset, s.len(), "unterminated template argument list");
            return None;
        };
        let ty_str = rest[1..gt].trim();
        let after_gt = rest[gt + 1..].trim_start();
        if !after_gt.starts_with('(') {
            return None;
        }
        let close = find_matching_delimiter(after_gt, 0, b'(', b')')?;
        if !after_gt[close + 1..].trim().is_empty() {
            return None;
        }

        let args: Vec<String> = split_top_level_args(&after_gt[1..close])
            .into_iter()
            .filter(|a| !a.is_empty())
            .collect();
        let expected_argc = if is_array_view { 3 } else { 2 };
        if args.len() != expected_argc {
            self.err(
                offset,
                s.len(),
                format!("expected {expected_argc} arguments, got {}", args.len()),
            );
            return None;
        }

        let ty = match self.env.resolve_type(ty_str, 0) {
            Ok(t) => t,
            Err(msg) => {
                self.err(offset, s.len(), msg);
                return None;
            }
        };

        if let Some(layout_err) = self.env.type_layout_error(&ty) {
            self.err(offset, s.len(), layout_err);
            return None;
        }

        // Validate template type T.
        if !self.env.f16_enabled && self.env.type_uses_f16(&ty) {
            self.err(
                offset,
                s.len(),
                format!("view type `{ty_str}` uses `f16`, which requires `enable f16;`"),
            );
            return None;
        }
        if !self.env.is_host_shareable(&ty) {
            self.err(
                offset,
                s.len(),
                format!("view type `{ty_str}` must be a host-shareable non-atomic, non-buffer type"),
            );
            return None;
        }
        if is_array_view && self.env.has_fixed_footprint(&ty) {
            self.err(
                offset,
                s.len(),
                format!("`bufferArrayView` type `{ty_str}` must not have a fixed footprint"),
            );
            return None;
        }

        let Some(buf) = self.resolve_buffer_ptr_arg(&args[0], scopes) else {
            self.err(
                offset,
                s.len(),
                format!("first argument `{}` must be a pointer to a buffer", args[0]),
            );
            return None;
        };

        let align = self.env.align_of(&ty).unwrap_or(1);
        let min_type_size = self.env.min_type_size(&ty).unwrap_or(0);
        let array_offset = self.env.array_offset(&ty);
        let runtime_stride = self.env.runtime_array_stride(&ty);

        // Validate offset & size early-eval constraints.
        let off_eval = self.eval_scoped_int(&args[1], scopes);
        let size_eval = if is_array_view {
            Some(self.eval_scoped_int(&args[2], scopes))
        } else {
            None
        };

        self.validate_view_early_eval(
            offset,
            s.len(),
            is_array_view,
            &buf.spec,
            align,
            min_type_size,
            array_offset,
            runtime_stride,
            &off_eval,
            size_eval.as_ref(),
        );

        self.record_view_size(cur_fn, &buf.root_var, min_type_size);

        let lowered_off_arg =
            self.lower_rvalue_expr(&args[1], offset, cur_fn, scopes, validate_only);
        let align_mask = !(align.saturating_sub(1) as u32);
        let off_expr = format!("(u32(({lowered_off_arg}) | 0) & 0x{align_mask:08x}u)");

        let len = if is_array_view {
            let lowered_size_arg =
                self.lower_rvalue_expr(&args[2], offset, cur_fn, scopes, validate_only);
            Some(ViewLen::Expr(format!("u32(({lowered_size_arg}) | 0)")))
        } else if !self.env.has_fixed_footprint(&ty) {
            let buf_len = self.buffer_length_expr(&buf, validate_only);
            Some(ViewLen::Remaining { buf_len })
        } else {
            None
        };

        Some(ViewBinding {
            root_var: buf.root_var,
            space: buf.space,
            access: buf.access,
            ty,
            off_expr,
            len,
        })
    }

    #[allow(clippy::too_many_arguments)]
    fn validate_view_early_eval(
        &mut self,
        offset: usize,
        len: usize,
        is_array_view: bool,
        buf_spec: &BufferSpec,
        align: u64,
        min_type_size: u64,
        array_offset: u64,
        runtime_stride: Option<u64>,
        off_eval: &IntEval,
        size_eval: Option<&IntEval>,
    ) {
        let is_bake = self.env.eval.constants.is_some();

        // Check offset type & negativity & alignment.
        let off_val: Option<(i128, bool)> = match off_eval {
            IntEval::Const(v) => Some((*v, true)),
            IntEval::Override { val: Some(v), .. } if is_bake => Some((*v, false)),
            IntEval::TypeError(msg) => {
                self.err(offset, len, format!("invalid offset expression: {msg}"));
                None
            }
            _ => None,
        };

        if let Some((ov, _)) = off_val {
            if ov < 0 {
                self.err(offset, len, format!("buffer view offset `{ov}` cannot be negative"));
            } else {
                let ovu = ov as u128;
                if align > 0 && ovu % (align as u128) != 0 {
                    self.err(
                        offset,
                        len,
                        format!("buffer view offset `{ov}` is not aligned to {align} bytes"),
                    );
                }
                if ovu + (min_type_size as u128) > u32::MAX as u128 {
                    self.err(offset, len, "buffer view offset + type size exceeds u32 range");
                }
            }
        }

        // Check size (for bufferArrayView).
        let sz_val: Option<(i128, bool)> = match size_eval {
            Some(IntEval::Const(v)) => Some((*v, true)),
            Some(IntEval::Override { val: Some(v), .. }) if is_bake => Some((*v, false)),
            Some(IntEval::TypeError(msg)) => {
                self.err(offset, len, format!("invalid size expression: {msg}"));
                None
            }
            _ => None,
        };

        if let Some((sv, _)) = sz_val {
            if sv < 0 {
                self.err(offset, len, format!("bufferArrayView size `{sv}` cannot be negative"));
            } else {
                let svu = sv as u128;
                if svu < min_type_size as u128 {
                    self.err(
                        offset,
                        len,
                        format!(
                            "bufferArrayView size `{sv}` is smaller than MinTypeSize `{min_type_size}`"
                        ),
                    );
                } else if let Some(stride) = runtime_stride {
                    if stride > 0 && (svu - array_offset as u128) % (stride as u128) != 0 {
                        self.err(
                            offset,
                            len,
                            format!(
                                "bufferArrayView size `{sv}` minus array offset `{array_offset}` is not a multiple of stride `{stride}`"
                            ),
                        );
                    }
                }
            }
        }

        // Check against known buffer size N.
        let buf_size: Option<u64> = match buf_spec {
            BufferSpec::SizedConst(n) => Some(*n),
            BufferSpec::SizedOverride {
                resolved: Some(n), ..
            } if is_bake && *n > 0 => Some(*n as u64),
            _ => None,
        };

        if let Some(n) = buf_size {
            if min_type_size > n {
                self.err(
                    offset,
                    len,
                    format!("view type minimum size `{min_type_size}` exceeds buffer size `{n}`"),
                );
            }
            if is_array_view {
                if off_val.is_some() || sz_val.is_some() {
                    let o = off_val.map_or(0i128, |(v, _)| v.max(0)) as u128;
                    let s = sz_val.map_or(0i128, |(v, _)| v.max(0)) as u128;
                    if o + s > n as u128 {
                        self.err(
                            offset,
                            len,
                            format!(
                                "bufferArrayView offset ({o}) + size ({s}) exceeds buffer size ({n})"
                            ),
                        );
                    }
                }
            } else if let Some((ov, _)) = off_val {
                if ov >= 0 && (ov as u128) + (min_type_size as u128) > n as u128 {
                    self.err(
                        offset,
                        len,
                        format!(
                            "bufferView offset ({ov}) + MinTypeSize ({min_type_size}) exceeds buffer size ({n})"
                        ),
                    );
                }
            }
        }
    }

    fn eval_view_len_expr(&mut self, view_len: &ViewLen, off_expr: &str) -> String {
        match view_len {
            ViewLen::Expr(expr) => expr.clone(),
            ViewLen::Remaining { buf_len } => {
                let rem_fn = self.helpers.ensure_rem_len();
                format!("{rem_fn}({buf_len}, {off_expr})")
            }
        }
    }

    fn buffer_length_expr(&self, buf: &BufferBinding, validate_only: bool) -> String {
        match &buf.spec {
            BufferSpec::SizedConst(n) => format!("{n}u"),
            BufferSpec::SizedOverride {
                expr, resolved, ..
            } => {
                if let (Some(_), Some(n)) = (self.env.eval.constants, resolved) {
                    format!("{}u", (*n).max(0))
                } else {
                    format!("u32({expr})")
                }
            }
            BufferSpec::Unsized => {
                if validate_only || buf.root_var.starts_with("__param_") {
                    "0u".to_string()
                } else {
                    format!("(arrayLength(&{}) * 4u)", buf.root_var)
                }
            }
        }
    }

    fn fold_discarded_view_len(
        &mut self,
        cur_off: &mut String,
        cur_len: &mut Option<ViewLen>,
        is_direct_call: bool,
        validate_only: bool,
    ) {
        if let Some(ViewLen::Expr(sz)) = cur_len.take() {
            if is_direct_call && !validate_only {
                let keep_fn = self.helpers.ensure_keep_off();
                *cur_off = format!("{keep_fn}({cur_off}, {sz})");
            } else if is_direct_call && self.emit_validate_stubs {
                *cur_off = format!("(({cur_off}) + (({sz}) & 0u))");
            }
        }
    }

    fn try_resolve_view_access(
        &mut self,
        expr: &str,
        offset: usize,
        cur_fn: &str,
        scopes: &mut Vec<HashMap<String, LocalBinding>>,
        validate_only: bool,
    ) -> Option<ResolvedAccess> {
        let s = trim_outer_parens(expr.trim());
        if s.is_empty() {
            return None;
        }

        // Split off base expression and trailing postfix chain (`.ident` / `[index]`).
        let (base_raw, postfixes) = split_postfix_chain(s);
        let base_trimmed = trim_outer_parens(base_raw.trim());

        let (explicit_deref, ptr_expr) = if let Some(inner) = base_trimmed.strip_prefix('*') {
            (true, trim_outer_parens(inner.trim()))
        } else {
            (false, base_trimmed)
        };

        // Without `*`, a view can only be accessed via pointer composite access (at least one postfix).
        if !explicit_deref && postfixes.is_empty() {
            return None;
        }

        let (is_direct_call, view) = if is_plain_ident(ptr_expr) {
            (false, self.lookup_view_binding(ptr_expr, scopes)?)
        } else if is_buffer_view_builtin_call(ptr_expr) {
            (
                true,
                self.try_parse_buffer_view_call(ptr_expr, offset, cur_fn, scopes, validate_only)?,
            )
        } else {
            return None;
        };

        let mut cur_ty = view.ty;
        let mut cur_off = view.off_expr;
        let mut cur_len = view.len;
        let mut swizzle: Option<Vec<usize>> = None;
        let mut was_swizzled = false;
        let mut offset_check_expr = None;

        for step in postfixes {
            match step {
                PostfixStep::Member(field) => match &cur_ty {
                    ResolvedType::Struct(sname) => {
                        let member = self
                            .env
                            .structs
                            .get(sname)
                            .and_then(|info| info.members.iter().find(|m| m.name == field))
                            .cloned()?;
                        if member.offset > 0 {
                            cur_off = format!("(({cur_off}) + {}u)", member.offset);
                        }
                        if matches!(member.ty, ResolvedType::RuntimeArray { .. }) {
                            cur_len = match cur_len.take() {
                                Some(ViewLen::Expr(len)) if member.offset > 0 => {
                                    if validate_only {
                                        Some(ViewLen::Expr("0u".to_string()))
                                    } else {
                                        let rem_fn = self.helpers.ensure_rem_len();
                                        Some(ViewLen::Expr(format!(
                                            "{rem_fn}({len}, {}u)",
                                            member.offset
                                        )))
                                    }
                                }
                                other => other,
                            };
                        } else {
                            self.fold_discarded_view_len(
                                &mut cur_off,
                                &mut cur_len,
                                is_direct_call,
                                validate_only,
                            );
                        }
                        cur_ty = member.ty;
                    }
                    ResolvedType::Vector(n, sc) => {
                        let Some(indices) = swizzle_indices(&field) else {
                            self.err(
                                offset,
                                s.len(),
                                format!("invalid vector member `.{field}`"),
                            );
                            return None;
                        };
                        let avail = swizzle.as_ref().map_or(*n as usize, Vec::len);
                        if indices.iter().any(|&c| c >= avail) {
                            self.err(
                                offset,
                                s.len(),
                                format!(
                                    "vector swizzle `.{field}` is out of bounds for vector of length {avail}"
                                ),
                            );
                            return None;
                        }
                        if let Some(prev) = &swizzle {
                            let composed: Vec<usize> =
                                indices.iter().map(|&i| prev[i]).collect();
                            if composed.len() == 1 {
                                let byte_delta = composed[0] as u64 * sc.size();
                                if byte_delta > 0 {
                                    cur_off = format!("(({cur_off}) + {byte_delta}u)");
                                }
                                cur_ty = ResolvedType::Scalar(*sc);
                                self.fold_discarded_view_len(
                                    &mut cur_off,
                                    &mut cur_len,
                                    is_direct_call,
                                    validate_only,
                                );
                                swizzle = None;
                                was_swizzled = true;
                            } else {
                                swizzle = Some(composed);
                            }
                        } else if indices.len() == 1 {
                            let byte_delta = indices[0] as u64 * sc.size();
                            if byte_delta > 0 {
                                cur_off = format!("(({cur_off}) + {byte_delta}u)");
                            }
                            cur_ty = ResolvedType::Scalar(*sc);
                            self.fold_discarded_view_len(
                                &mut cur_off,
                                &mut cur_len,
                                is_direct_call,
                                validate_only,
                            );
                        } else {
                            swizzle = Some(indices);
                            was_swizzled = true;
                        }
                    }
                    _ => return None,
                },
                PostfixStep::Index(idx_raw) => {
                    let const_idx = match self.eval_scoped_int(&idx_raw, scopes) {
                        IntEval::Const(v) => Some(v),
                        _ => None,
                    };
                    let lowered_idx =
                        self.lower_rvalue_expr(&idx_raw, offset, cur_fn, scopes, validate_only);
                    let idx_u32 = format!("u32(({lowered_idx}) | 0)");
                    match &cur_ty {
                        ResolvedType::Array {
                            elem,
                            count,
                            stride,
                        } => {
                            if let Some(v) = const_idx {
                                if v < 0 || v as u128 >= *count as u128 {
                                    self.err(
                                        offset,
                                        s.len(),
                                        format!("constant index {v} out of bounds for length {count}"),
                                    );
                                    return None;
                                }
                            }
                            self.fold_discarded_view_len(
                                &mut cur_off,
                                &mut cur_len,
                                is_direct_call,
                                validate_only,
                            );
                            let clamped = if *count > 0 {
                                format!("min({idx_u32}, {}u)", count - 1)
                            } else {
                                idx_u32
                            };
                            cur_off = format!("(({cur_off}) + ({clamped}) * {stride}u)");
                            cur_ty = (**elem).clone();
                        }
                        ResolvedType::RuntimeArray { elem, stride } => {
                            if let Some(v) = const_idx {
                                if v < 0 {
                                    self.err(
                                        offset,
                                        s.len(),
                                        format!("constant index {v} cannot be negative"),
                                    );
                                    return None;
                                }
                            }
                            match cur_len.take() {
                                Some(ViewLen::Remaining { buf_len }) => {
                                    if validate_only {
                                        cur_off = format!("(({cur_off}) + ({idx_u32}) * {stride}u)");
                                    } else {
                                        let rt_idx_fn = self.helpers.ensure_rt_idx();
                                        cur_off = format!(
                                            "{rt_idx_fn}({cur_off}, {buf_len}, {idx_u32}, {stride}u)"
                                        );
                                    }
                                }
                                Some(ViewLen::Expr(len)) => {
                                    if validate_only {
                                        cur_off = format!(
                                            "(({cur_off}) + ({idx_u32}) * {stride}u + (({len}) & 0u))"
                                        );
                                    } else {
                                        let sized_rt_idx_fn = self.helpers.ensure_sized_rt_idx();
                                        cur_off = format!(
                                            "{sized_rt_idx_fn}({cur_off}, {len}, {idx_u32}, {stride}u)"
                                        );
                                    }
                                }
                                None => {
                                    cur_off = format!("(({cur_off}) + ({idx_u32}) * {stride}u)");
                                }
                            }
                            cur_ty = (**elem).clone();
                        }
                        ResolvedType::Matrix(c, r, sc) => {
                            if let Some(v) = const_idx {
                                if v < 0 || v as u128 >= *c as u128 {
                                    self.err(
                                        offset,
                                        s.len(),
                                        format!("constant index {v} out of bounds for length {c}"),
                                    );
                                    return None;
                                }
                            }
                            self.fold_discarded_view_len(
                                &mut cur_off,
                                &mut cur_len,
                                is_direct_call,
                                validate_only,
                            );
                            let col_ty = ResolvedType::Vector(*r, *sc);
                            let col_align = self.env.align_of(&col_ty).unwrap_or(4);
                            let col_size = self.env.size_of(&col_ty).unwrap_or(4);
                            let col_stride = round_up(col_size, col_align);
                            let clamped = format!("min({idx_u32}, {}u)", c.saturating_sub(1));
                            cur_off = format!("(({cur_off}) + ({clamped}) * {col_stride}u)");
                            cur_ty = col_ty;
                        }
                        ResolvedType::Vector(n, sc) => {
                            let bound = swizzle.as_ref().map_or(*n as usize, Vec::len);
                            if let Some(v) = const_idx {
                                if v < 0 || v as u128 >= bound as u128 {
                                    self.err(
                                        offset,
                                        s.len(),
                                        format!("constant index {v} out of bounds for length {bound}"),
                                    );
                                    return None;
                                }
                            }
                            self.fold_discarded_view_len(
                                &mut cur_off,
                                &mut cur_len,
                                is_direct_call,
                                validate_only,
                            );
                            if let Some(prev) = swizzle.take() {
                                was_swizzled = true;
                                let clamped =
                                    format!("min({idx_u32}, {}u)", prev.len().saturating_sub(1));
                                let map_elems: Vec<String> =
                                    prev.iter().map(|&c| format!("{c}u")).collect();
                                let lane = format!(
                                    "(array<u32, {}>({})[{clamped}])",
                                    prev.len(),
                                    map_elems.join(", ")
                                );
                                cur_off = format!("(({cur_off}) + {lane} * {}u)", sc.size());
                            } else {
                                let clamped = format!("min({idx_u32}, {}u)", n.saturating_sub(1));
                                cur_off = format!("(({cur_off}) + ({clamped}) * {}u)", sc.size());
                            }
                            cur_ty = ResolvedType::Scalar(*sc);
                        }
                        _ => return None,
                    }
                }
            }
        }

        if is_direct_call {
            offset_check_expr = None;
        }

        Some(ResolvedAccess {
            root_var: view.root_var,
            space: view.space,
            access: view.access,
            ty: cur_ty,
            off_expr: cur_off,
            len: cur_len,
            swizzle,
            was_swizzled,
            offset_check_expr,
        })
    }

    fn emit_view_load(&mut self, access: &ResolvedAccess, validate_only: bool) -> String {
        if validate_only {
            if !self.emit_validate_stubs {
                return "0u".to_string();
            }
            if !self.env.has_fixed_footprint(&access.ty) {
                let wgsl_ty = self.env.wgsl_type_name(&access.ty);
                if wgsl_ty.is_empty() {
                    return "0u".to_string();
                }
                return format!("{wgsl_ty}()");
            }
            let stub_fn = self.helpers.ensure_stub_load(&self.env, &access.ty);
            let base = format!("{stub_fn}({})", access.off_expr);
            if let Some(indices) = &access.swizzle {
                const LETTERS: [char; 4] = ['x', 'y', 'z', 'w'];
                let swz: String = indices.iter().map(|&i| LETTERS[i]).collect();
                return format!("({base}).{swz}");
            }
            return base;
        }
        let ld_fn = self.helpers.ensure_load(&self.env, &access.root_var, &access.ty);
        let base = format!("{ld_fn}({})", access.off_expr);
        if let Some(indices) = &access.swizzle {
            const LETTERS: [char; 4] = ['x', 'y', 'z', 'w'];
            let swz: String = indices.iter().map(|&i| LETTERS[i]).collect();
            format!("({base}).{swz}")
        } else {
            base
        }
    }

    fn emit_view_store(
        &mut self,
        access: &ResolvedAccess,
        op: &str,
        rhs: &str,
        offset: usize,
        validate_only: bool,
    ) -> String {
        if access.space == AddrSpace::Uniform || access.access == AccessMode::Read {
            self.err(offset, 1, "cannot write through a read-only buffer view");
            return ";".to_string();
        }

        if let Some(indices) = &access.swizzle {
            // Check duplicate components in swizzle write.
            let mut seen = HashSet::new();
            if indices.iter().any(|&c| !seen.insert(c)) {
                self.err(offset, 1, "swizzle assignment cannot have duplicate components");
                return ";".to_string();
            }
        }

        if validate_only {
            if !self.emit_validate_stubs {
                return ";".to_string();
            }
            let expected_ty = if let Some(indices) = &access.swizzle {
                if let ResolvedType::Vector(_, sc) = access.ty {
                    if indices.len() == 1 {
                        ResolvedType::Scalar(sc)
                    } else {
                        ResolvedType::Vector(indices.len() as u32, sc)
                    }
                } else {
                    access.ty.clone()
                }
            } else {
                access.ty.clone()
            };
            let wgsl_ty = self.env.wgsl_type_name(&expected_ty);
            if wgsl_ty.is_empty() || !self.env.has_fixed_footprint(&expected_ty) {
                return format!("{{ _ = ({}); _ = ({rhs}); }}", access.off_expr);
            }
            let val_tmp = self.next_temp("v");
            return format!(
                "{{ _ = ({}); var {val_tmp} : {wgsl_ty}; {val_tmp} {op} ({rhs}); }}",
                access.off_expr
            );
        }

        if let Some(indices) = &access.swizzle {
            let ResolvedType::Vector(_, sc) = access.ty else {
                return ";".to_string();
            };
            let sc_ty = ResolvedType::Scalar(sc);
            let st_fn = self.helpers.ensure_store(&self.env, &access.root_var, &sc_ty);
            let swz_ty = if indices.len() == 1 {
                sc.wgsl().to_string()
            } else {
                format!("vec{}<{}>", indices.len(), sc.wgsl())
            };
            let off_tmp = self.next_temp("o");
            let mut stmts = format!("{{ let {off_tmp} : u32 = {}; ", access.off_expr);

            if op == "=" {
                let val_tmp = self.next_temp("v");
                stmts.push_str(&format!("let {val_tmp} : {swz_ty} = ({rhs}); "));
                for (i, &comp) in indices.iter().enumerate() {
                    let lane_off = comp as u64 * sc.size();
                    let lane_val = if indices.len() == 1 {
                        val_tmp.clone()
                    } else {
                        format!("{val_tmp}[{i}u]")
                    };
                    stmts.push_str(&format!("{st_fn}({off_tmp} + {lane_off}u, {lane_val}); "));
                }
            } else {
                let binop = &op[..op.len() - 1];
                let ld_fn = self.helpers.ensure_load(&self.env, &access.root_var, &sc_ty);
                let res_tmp = self.next_temp("r");

                if indices.len() == 1 {
                    let lane_off = indices[0] as u64 * sc.size();
                    stmts.push_str(&format!(
                        "let {res_tmp} : {swz_ty} = {ld_fn}({off_tmp} + {lane_off}u) {binop} ({rhs}); "
                    ));
                    stmts.push_str(&format!("{st_fn}({off_tmp} + {lane_off}u, {res_tmp}); "));
                } else {
                    let cur_tmp = self.next_temp("c");
                    let loads: Vec<String> = indices
                        .iter()
                        .map(|&comp| {
                            let lane_off = comp as u64 * sc.size();
                            format!("{ld_fn}({off_tmp} + {lane_off}u)")
                        })
                        .collect();
                    stmts.push_str(&format!(
                        "let {cur_tmp} : {swz_ty} = {swz_ty}({}); ",
                        loads.join(", ")
                    ));
                    stmts.push_str(&format!(
                        "let {res_tmp} : {swz_ty} = {cur_tmp} {binop} ({rhs}); "
                    ));
                    for (i, &comp) in indices.iter().enumerate() {
                        let lane_off = comp as u64 * sc.size();
                        stmts.push_str(&format!(
                            "{st_fn}({off_tmp} + {lane_off}u, {res_tmp}[{i}u]); "
                        ));
                    }
                }
            }

            stmts.push('}');
            return stmts;
        }

        let st_fn = self.helpers.ensure_store(&self.env, &access.root_var, &access.ty);
        if op == "=" {
            format!("{st_fn}({}, ({rhs}));", access.off_expr)
        } else {
            let binop = &op[..op.len() - 1];
            let ld_fn = self.helpers.ensure_load(&self.env, &access.root_var, &access.ty);
            let off_tmp = self.next_temp("o");
            format!(
                "{{ let {off_tmp} : u32 = {}; {st_fn}({off_tmp}, {ld_fn}({off_tmp}) {binop} ({rhs})); }}",
                access.off_expr
            )
        }
    }

    fn emit_view_inc_dec(
        &mut self,
        access: &ResolvedAccess,
        is_inc: bool,
        offset: usize,
        validate_only: bool,
    ) -> String {
        if access.space == AddrSpace::Uniform || access.access == AccessMode::Read {
            self.err(offset, 1, "cannot modify a read-only buffer view");
            return ";".to_string();
        }
        if validate_only {
            if !self.emit_validate_stubs {
                return ";".to_string();
            }
            let wgsl_ty = self.env.wgsl_type_name(&access.ty);
            if wgsl_ty.is_empty() || !self.env.has_fixed_footprint(&access.ty) {
                return format!("_ = ({});", access.off_expr);
            }
            let val_tmp = self.next_temp("v");
            let inc_op = if is_inc { "++" } else { "--" };
            return format!(
                "{{ _ = ({}); var {val_tmp} : {wgsl_ty}; {val_tmp}{inc_op}; }}",
                access.off_expr
            );
        }
        let one = match access.ty {
            ResolvedType::Scalar(ScalarTy::I32) => "1i",
            _ => "1u",
        };
        let op = if is_inc { "+" } else { "-" };
        let ld_fn = self.helpers.ensure_load(&self.env, &access.root_var, &access.ty);
        let st_fn = self.helpers.ensure_store(&self.env, &access.root_var, &access.ty);
        let off_tmp = self.next_temp("o");
        format!(
            "{{ let {off_tmp} : u32 = {}; {st_fn}({off_tmp}, {ld_fn}({off_tmp}) {op} {one}); }}",
            access.off_expr
        )
    }

    fn lower_rvalue_expr(
        &mut self,
        expr: &str,
        offset: usize,
        cur_fn: &str,
        scopes: &mut Vec<HashMap<String, LocalBinding>>,
        validate_only: bool,
    ) -> String {
        let trimmed = expr.trim();
        if trimmed.is_empty() {
            return String::new();
        }

        // Fast-check whole expression as a view dereference / composite access.
        let err_before = self.errors.len();
        if let Some(access) =
            self.try_resolve_view_access(trimmed, offset, cur_fn, scopes, validate_only)
        {
            return self.emit_view_load(&access, validate_only);
        }
        if self.errors.len() > err_before {
            return "0u".to_string();
        }

        // Walk expression tokens and lower embedded buffer/view expressions.
        let mut out = String::with_capacity(expr.len());
        let bytes = expr.as_bytes();
        let mut i = 0usize;

        while i < bytes.len() {
            // Check `(*view)...` or `*view...` at current position.
            if bytes[i] == b'*' && is_prefix_deref_position(expr, i) {
                if let Some((end, lowered)) =
                    self.try_lower_deref_at(expr, i, offset + i, cur_fn, scopes, validate_only)
                {
                    out.push_str(&lowered);
                    i = end;
                    continue;
                }
            }

            if bytes[i] == b'(' {
                if let Some(close) = find_matching_delimiter(expr, i, b'(', b')') {
                    let inner = expr[i + 1..close].trim();
                    if inner.starts_with('*') && !is_call_open_paren(expr, i) {
                        let full_end = extend_postfix_end(expr, close + 1);
                        let candidate = &expr[i..full_end];
                        let err_before = self.errors.len();
                        if let Some(access) = self.try_resolve_view_access(
                            candidate,
                            offset + i,
                            cur_fn,
                            scopes,
                            validate_only,
                        ) {
                            let ld = self.emit_view_load(&access, validate_only);
                            out.push_str(&ld);
                            i = full_end;
                            continue;
                        }
                        if self.errors.len() > err_before {
                            out.push_str("0u");
                            i = full_end;
                            continue;
                        }
                    }
                    let lowered_inner = self.lower_rvalue_expr(
                        &expr[i + 1..close],
                        offset + i + 1,
                        cur_fn,
                        scopes,
                        validate_only,
                    );
                    out.push('(');
                    out.push_str(&lowered_inner);
                    out.push(')');
                    i = close + 1;
                    continue;
                }
            }

            // Consume numeric literals whole so suffixes (`0u`, `1i`, `2f`, `3h`, `0x10u`)
            // are never mistaken for identifiers like a buffer variable named `u` or `f`.
            if bytes[i].is_ascii_digit() {
                let num_start = i;
                i += 1;
                while i < bytes.len()
                    && (bytes[i].is_ascii_alphanumeric() || bytes[i] == b'.' || bytes[i] == b'_')
                {
                    if matches!(bytes[i], b'e' | b'E' | b'p' | b'P')
                        && i + 1 < bytes.len()
                        && matches!(bytes[i + 1], b'+' | b'-')
                    {
                        i += 2;
                        continue;
                    }
                    i += 1;
                }
                out.push_str(&expr[num_start..i]);
                continue;
            }

            if let Some((ident, ident_end)) = read_ident(expr, i) {
                let prev_non_ws = expr[..i].trim_end().as_bytes().last().copied();
                let is_member = prev_non_ws == Some(b'.');

                if !is_member {
                    // 1. `bufferLength(arg)`
                    if ident == "bufferLength" && !self.is_shadowed_local(ident, scopes) {
                        let open = skip_ws_and_comments(bytes, ident_end);
                        if open < bytes.len() && bytes[open] == b'(' {
                            if let Some(close) = find_matching_delimiter(expr, open, b'(', b')') {
                                let args: Vec<String> = split_top_level_args(&expr[open + 1..close])
                                    .into_iter()
                                    .filter(|a| !a.is_empty())
                                    .collect();
                                if args.len() != 1 {
                                    self.err(
                                        offset + i,
                                        close + 1 - i,
                                        format!("bufferLength expects 1 argument, got {}", args.len()),
                                    );
                                    out.push_str("0u");
                                } else if let Some(buf) =
                                    self.resolve_buffer_ptr_arg(&args[0], scopes)
                                {
                                    self.record_buf_ref(cur_fn, &buf.root_var);
                                    out.push_str(&self.buffer_length_expr(&buf, validate_only));
                                } else {
                                    self.err(
                                        offset + i,
                                        close + 1 - i,
                                        format!(
                                            "bufferLength argument `{}` must be a pointer to a buffer",
                                            args[0]
                                        ),
                                    );
                                    out.push_str("0u");
                                }
                                i = close + 1;
                                continue;
                            }
                        }
                    }

                    // 2. `arrayLength(arg)` on a buffer view (or reject buffer pointer)
                    if ident == "arrayLength" && !self.is_shadowed_local(ident, scopes) {
                        let open = skip_ws_and_comments(bytes, ident_end);
                        if open < bytes.len() && bytes[open] == b'(' {
                            if let Some(close) = find_matching_delimiter(expr, open, b'(', b')') {
                                let arg_str = expr[open + 1..close].trim();
                                if let Some(len_expr) = self.try_lower_view_array_length(
                                    arg_str,
                                    offset + i,
                                    cur_fn,
                                    scopes,
                                    validate_only,
                                ) {
                                    out.push_str(&len_expr);
                                    i = close + 1;
                                    continue;
                                }
                                if self.resolve_buffer_ptr_arg(arg_str, scopes).is_some() {
                                    self.err(
                                        offset + i,
                                        close + 1 - i,
                                        "arrayLength cannot be called on a buffer pointer; use bufferLength instead",
                                    );
                                    out.push_str("0u");
                                    i = close + 1;
                                    continue;
                                }
                            }
                        }
                    }

                    // 3. `bufferView<T>(...)` / `bufferArrayView<T>(...)` with pointer composite access
                    if matches!(ident, "bufferView" | "bufferArrayView")
                        && !self.is_shadowed_local(ident, scopes)
                    {
                        let lt = skip_ws_and_comments(bytes, ident_end);
                        if lt < bytes.len() && bytes[lt] == b'<' {
                            if let Some(gt) = find_matching_angle(expr, lt) {
                                let open = skip_ws_and_comments(bytes, gt + 1);
                                if open < bytes.len() && bytes[open] == b'(' {
                                    if let Some(close) =
                                        find_matching_delimiter(expr, open, b'(', b')')
                                    {
                                        let full_end = extend_postfix_end(expr, close + 1);
                                        if full_end > close + 1 {
                                            let candidate = &expr[i..full_end];
                                            let err_before = self.errors.len();
                                            if let Some(access) = self.try_resolve_view_access(
                                                candidate,
                                                offset + i,
                                                cur_fn,
                                                scopes,
                                                validate_only,
                                            ) {
                                                let ld = self.emit_view_load(&access, validate_only);
                                                out.push_str(&ld);
                                                i = full_end;
                                                continue;
                                            }
                                            if self.errors.len() > err_before {
                                                out.push_str("0u");
                                                i = full_end;
                                                continue;
                                            }
                                        }
                                        // Bare view call in rvalue position without deref -> validate & error.
                                        let _ = self.try_parse_buffer_view_call(
                                            &expr[i..close + 1],
                                            offset + i,
                                            cur_fn,
                                            scopes,
                                            validate_only,
                                        );
                                        self.err(
                                            offset + i,
                                            close + 1 - i,
                                            "cannot use buffer view pointer directly as a value",
                                        );
                                        out.push_str("0u");
                                        i = close + 1;
                                        continue;
                                    }
                                }
                            }
                        }
                    }

                    // 4. Local view pointer variable with pointer composite access (`p[i]`, `p.field`)
                    if self.lookup_view_binding(ident, scopes).is_some() {
                        let full_end = extend_postfix_end(expr, ident_end);
                        if full_end > ident_end {
                            let candidate = &expr[i..full_end];
                            let err_before = self.errors.len();
                            if let Some(access) = self.try_resolve_view_access(
                                candidate,
                                offset + i,
                                cur_fn,
                                scopes,
                                validate_only,
                            ) {
                                let ld = self.emit_view_load(&access, validate_only);
                                out.push_str(&ld);
                                i = full_end;
                                continue;
                            }
                            if self.errors.len() > err_before {
                                out.push_str("0u");
                                i = full_end;
                                continue;
                            }
                        }
                    }

                    // 5. User function call `callee(...)`
                    if self.fns.contains_key(ident) {
                        let open = skip_ws_and_comments(bytes, ident_end);
                        if open < bytes.len() && bytes[open] == b'(' {
                            if let Some(close) = find_matching_delimiter(expr, open, b'(', b')') {
                                let args_raw = &expr[open + 1..close];
                                let args: Vec<String> = if args_raw.trim().is_empty() {
                                    Vec::new()
                                } else {
                                    split_top_level_args(args_raw)
                                        .into_iter()
                                        .filter(|a| !a.is_empty())
                                        .collect()
                                };
                                let call_out = self.lower_user_call(
                                    ident,
                                    &args,
                                    offset + i,
                                    cur_fn,
                                    scopes,
                                    validate_only,
                                );
                                out.push_str(&call_out);
                                i = close + 1;
                                continue;
                            }
                        }
                    }

                    // 6. Surviving local buffer pointer or bare/address-of module buffer variable
                    if self.lookup_buffer_binding(ident, scopes).is_some() {
                        self.err(
                            offset + i,
                            ident.len(),
                            format!("invalid use of buffer pointer `{ident}`"),
                        );
                        out.push_str("0u");
                        i = ident_end;
                        continue;
                    }
                    if self.module_buffers.contains_key(ident)
                        && !self.is_shadowed_local(ident, scopes)
                    {
                        if prev_non_ws == Some(b'&') {
                            self.err(
                                offset + i,
                                ident.len(),
                                format!("invalid use of buffer pointer `&{ident}`"),
                            );
                        } else {
                            self.err(
                                offset + i,
                                ident.len(),
                                format!("expression cannot evaluate to buffer type `{ident}`"),
                            );
                        }
                        out.push_str("0u");
                        i = ident_end;
                        continue;
                    }
                }

                out.push_str(ident);
                i = ident_end;
                continue;
            }

            if bytes[i] < 0x80 {
                out.push(bytes[i] as char);
                i += 1;
            } else {
                let ch = expr[i..].chars().next().unwrap();
                out.push(ch);
                i += ch.len_utf8();
            }
        }

        out
    }

    fn try_lower_deref_at(
        &mut self,
        expr: &str,
        star_pos: usize,
        offset: usize,
        cur_fn: &str,
        scopes: &mut Vec<HashMap<String, LocalBinding>>,
        validate_only: bool,
    ) -> Option<(usize, String)> {
        let bytes = expr.as_bytes();
        let p = skip_ws_and_comments(bytes, star_pos + 1);
        let base_end = if p < bytes.len() && bytes[p] == b'(' {
            find_matching_delimiter(expr, p, b'(', b')')? + 1
        } else if let Some((ident, ident_end)) = read_ident(expr, p) {
            if matches!(ident, "bufferView" | "bufferArrayView") {
                let lt = skip_ws_and_comments(bytes, ident_end);
                if lt < bytes.len() && bytes[lt] == b'<' {
                    let gt = find_matching_angle(expr, lt)?;
                    let open = skip_ws_and_comments(bytes, gt + 1);
                    if open < bytes.len() && bytes[open] == b'(' {
                        find_matching_delimiter(expr, open, b'(', b')')? + 1
                    } else {
                        ident_end
                    }
                } else {
                    ident_end
                }
            } else {
                ident_end
            }
        } else {
            return None;
        };

        let full_end = extend_postfix_end(expr, base_end);
        let candidate = &expr[star_pos..full_end];
        let access = self.try_resolve_view_access(candidate, offset, cur_fn, scopes, validate_only)?;
        let ld = self.emit_view_load(&access, validate_only);
        Some((full_end, ld))
    }

    fn try_lower_view_array_length(
        &mut self,
        arg_str: &str,
        offset: usize,
        cur_fn: &str,
        scopes: &mut Vec<HashMap<String, LocalBinding>>,
        validate_only: bool,
    ) -> Option<String> {
        let view = self.try_parse_view_expr(arg_str, offset, cur_fn, scopes, validate_only)?;
        let ResolvedType::RuntimeArray { stride, .. } = view.ty else {
            return None;
        };
        let view_len = view.len?;
        if stride == 0 {
            return Some("0u".to_string());
        }
        if validate_only {
            if !self.emit_validate_stubs {
                return Some("0u".to_string());
            }
            return match view_len {
                ViewLen::Expr(len_expr) => {
                    Some(format!("((({}) & 0u) + (({len_expr}) & 0u))", view.off_expr))
                }
                ViewLen::Remaining { .. } => Some(format!("(({}) & 0u)", view.off_expr)),
            };
        }
        match view_len {
            ViewLen::Remaining { buf_len } => {
                let rem_fn = self.helpers.ensure_rem_len();
                Some(format!("({rem_fn}({buf_len}, {}) / {stride}u)", view.off_expr))
            }
            ViewLen::Expr(len_expr) => {
                let arr_len_fn = self.helpers.ensure_arr_len();
                Some(format!("{arr_len_fn}({}, {len_expr}, {stride}u)", view.off_expr))
            }
        }
    }

    fn lower_user_call(
        &mut self,
        callee_name: &str,
        args: &[String],
        offset: usize,
        cur_fn: &str,
        scopes: &mut Vec<HashMap<String, LocalBinding>>,
        validate_only: bool,
    ) -> String {
        let Some(callee) = self.fns.get(callee_name).cloned() else {
            let lowered_args: Vec<String> = args
                .iter()
                .map(|a| self.lower_rvalue_expr(a, offset, cur_fn, scopes, validate_only))
                .collect();
            return format!("{callee_name}({})", lowered_args.join(", "));
        };

        // Check whether any argument is a buffer pointer or view pointer, OR callee expects buffer ptr.
        let mut spec_args: Vec<Option<SpecParamArg>> = Vec::with_capacity(args.len());
        let mut call_pass_args: Vec<String> = Vec::new();
        let mut needs_spec = callee.has_buffer_param;

        for (idx, arg) in args.iter().enumerate() {
            let param = callee.params.get(idx);
            if let Some(bb) = self.resolve_buffer_ptr_arg(arg, scopes) {
                needs_spec = true;
                if let Some(p) = param {
                    match &p.ty {
                        ResolvedType::Ptr {
                            space,
                            pointee,
                            access,
                        } => {
                            if let ResolvedType::Buffer(param_spec) = pointee.as_ref() {
                                if *space != bb.space
                                    || *access != bb.access
                                    || !buffer_arg_matches_param(&bb.declared_spec, param_spec)
                                {
                                    self.err(
                                        offset,
                                        callee_name.len(),
                                        format!(
                                            "buffer pointer argument `{arg}` does not match parameter `{}`",
                                            p.name
                                        ),
                                    );
                                }
                                let eff = BufferBinding {
                                    root_var: bb.root_var.clone(),
                                    space: bb.space,
                                    access: bb.access,
                                    spec: effective_buffer_spec(&bb.spec, param_spec),
                                    declared_spec: param_spec.clone(),
                                };
                                self.record_buf_ref(cur_fn, &eff.root_var);
                                spec_args.push(Some(SpecParamArg::Buffer(eff)));
                            } else {
                                self.err(
                                    offset,
                                    callee_name.len(),
                                    format!(
                                        "buffer pointer argument `{arg}` passed to non-buffer pointer parameter `{}`",
                                        p.name
                                    ),
                                );
                                spec_args.push(None);
                            }
                        }
                        _ => {
                            self.err(
                                offset,
                                callee_name.len(),
                                format!(
                                    "buffer pointer argument `{arg}` passed to non-pointer parameter `{}`",
                                    p.name
                                ),
                            );
                            spec_args.push(None);
                        }
                    }
                } else {
                    spec_args.push(None);
                }
                continue;
            }

            // If parameter expects a buffer pointer, passing anything else is a type mismatch.
            if let Some(p) = param {
                if let ResolvedType::Ptr { pointee, .. } = &p.ty {
                    if matches!(pointee.as_ref(), ResolvedType::Buffer(_)) {
                        self.err(
                            offset,
                            callee_name.len(),
                            format!(
                                "argument `{arg}` does not match buffer pointer parameter `{}`",
                                p.name
                            ),
                        );
                        spec_args.push(None);
                        continue;
                    }
                }
            }

            // Check if argument is a buffer view pointer (`bufferView<T>`, `&(*view)[i]`, `view_let`).
            if let Some(vb) =
                self.try_parse_view_expr(arg, offset, cur_fn, scopes, validate_only)
            {
                needs_spec = true;
                if let Some(p) = param {
                    match &p.ty {
                        ResolvedType::Ptr {
                            space,
                            pointee,
                            access,
                        } => {
                            if *space != vb.space
                                || *access != vb.access
                                || !self.env.types_equal(pointee, &vb.ty)
                            {
                                self.err(
                                    offset,
                                    callee_name.len(),
                                    format!(
                                        "buffer view pointer argument `{arg}` does not match parameter `{}`",
                                        p.name
                                    ),
                                );
                            }
                        }
                        _ => {
                            self.err(
                                offset,
                                callee_name.len(),
                                format!(
                                    "buffer view pointer argument `{arg}` passed to non-pointer parameter `{}`",
                                    p.name
                                ),
                            );
                        }
                    }
                }
                call_pass_args.push(vb.off_expr);
                let len_mode = match vb.len {
                    None => SpecViewLenMode::None,
                    Some(ViewLen::Expr(len)) => {
                        call_pass_args.push(len);
                        SpecViewLenMode::ExplicitParam
                    }
                    Some(ViewLen::Remaining { buf_len }) => SpecViewLenMode::Remaining(buf_len),
                };
                spec_args.push(Some(SpecParamArg::View {
                    root_var: vb.root_var,
                    space: vb.space,
                    access: vb.access,
                    ty: vb.ty,
                    len_mode,
                }));
                continue;
            }

            let lowered = self.lower_rvalue_expr(arg, offset, cur_fn, scopes, validate_only);
            call_pass_args.push(lowered);
            spec_args.push(None);
        }

        if !needs_spec {
            self.record_callee(cur_fn, callee_name);
            return format!("{callee_name}({})", call_pass_args.join(", "));
        }

        if args.len() != callee.params.len() {
            self.err(
                offset,
                callee_name.len(),
                format!(
                    "function `{callee_name}` expects {} arguments, got {}",
                    callee.params.len(),
                    args.len()
                ),
            );
            return "0u".to_string();
        }

        if validate_only {
            if !self.emit_validate_stubs {
                return "0u".to_string();
            }
            let stub_name = self.create_validate_call_stub(&callee, &spec_args);
            return format!("{stub_name}({})", call_pass_args.join(", "));
        }

        let clone_name = self.get_or_create_specialized_fn(&callee, &spec_args);
        self.record_callee(cur_fn, &clone_name);
        format!("{clone_name}({})", call_pass_args.join(", "))
    }

    fn create_validate_call_stub(
        &mut self,
        callee: &FnDeclInfo,
        spec_args: &[Option<SpecParamArg>],
    ) -> String {
        self.clone_counter += 1;
        let stub_name = format!("_pe_bv_vcall_{}_{}", callee.name, self.clone_counter);
        let mut stub_params: Vec<String> = Vec::new();
        let mut p_idx = 0usize;

        for (param, spec) in callee.params.iter().zip(spec_args.iter()) {
            match spec {
                Some(SpecParamArg::Buffer(_)) => {}
                Some(SpecParamArg::View { len_mode, .. }) => {
                    stub_params.push(format!("_p{p_idx} : u32"));
                    p_idx += 1;
                    if matches!(len_mode, SpecViewLenMode::ExplicitParam) {
                        stub_params.push(format!("_p{p_idx} : u32"));
                        p_idx += 1;
                    }
                }
                None => {
                    stub_params.push(format!("_p{p_idx} : {}", param.ty_str));
                    p_idx += 1;
                }
            }
        }

        let def = match &callee.ret_ty_str {
            Some(r) => {
                let ret_ty = strip_leading_attrs_str(r);
                format!(
                    "fn {stub_name}({}) -> {ret_ty} {{\n  var _z : {ret_ty};\n  return _z;\n}}",
                    stub_params.join(", ")
                )
            }
            None => format!("fn {stub_name}({}) {{}}", stub_params.join(", ")),
        };
        self.clone_defs.push(def);
        stub_name
    }

    fn get_or_create_specialized_fn(
        &mut self,
        callee: &FnDeclInfo,
        spec_args: &[Option<SpecParamArg>],
    ) -> String {
        self.specialized_fn_names.insert(callee.name.clone());
        let key = format!("{}|{:?}", callee.name, spec_args);
        if let Some(existing) = self.clones.get(&key) {
            return existing.clone();
        }

        self.clone_counter += 1;
        let clone_name = format!("_pe_bv_fn_{}_{}", callee.name, self.clone_counter);
        self.clones.insert(key, clone_name.clone());

        let mut new_params: Vec<String> = Vec::new();
        let mut scope: Vec<HashMap<String, LocalBinding>> = vec![HashMap::new()];

        for (param, spec) in callee.params.iter().zip(spec_args.iter()) {
            match spec {
                Some(SpecParamArg::Buffer(bb)) => {
                    scope[0].insert(param.name.clone(), LocalBinding::BufferPtr(bb.clone()));
                }
                Some(SpecParamArg::View {
                    root_var,
                    space,
                    access,
                    ty,
                    len_mode,
                }) => {
                    let off_param = format!("_pe_bv_off_{}", param.name);
                    new_params.push(format!("{off_param} : u32"));
                    let len_binding = match len_mode {
                        SpecViewLenMode::None => None,
                        SpecViewLenMode::ExplicitParam => {
                            let lp = format!("_pe_bv_len_{}", param.name);
                            new_params.push(format!("{lp} : u32"));
                            Some(ViewLen::Expr(lp))
                        }
                        SpecViewLenMode::Remaining(buf_len) => Some(ViewLen::Remaining {
                            buf_len: buf_len.clone(),
                        }),
                    };
                    scope[0].insert(
                        param.name.clone(),
                        LocalBinding::ViewPtr(ViewBinding {
                            root_var: root_var.clone(),
                            space: *space,
                            access: *access,
                            ty: ty.clone(),
                            off_expr: off_param,
                            len: len_binding,
                        }),
                    );
                }
                None => {
                    let prefix = if param.attrs.is_empty() {
                        String::new()
                    } else {
                        format!("{} ", param.attrs)
                    };
                    new_params.push(format!("{prefix}{} : {}", param.name, param.ty_str));
                    scope[0].insert(param.name.clone(), LocalBinding::Shadowed);
                }
            }
        }

        let body = self.scan[callee.body_open + 1..callee.body_close].to_string();
        let lowered_body =
            self.lower_block_stmts(&body, callee.body_open + 1, &clone_name, &mut scope, false);
        let ret_part = match &callee.ret_ty_str {
            Some(r) => format!(" -> {r}"),
            None => String::new(),
        };
        let def = format!(
            "fn {clone_name}({}){ret_part} {{{lowered_body}}}",
            new_params.join(", ")
        );
        self.clone_defs.push(def);
        clone_name
    }

    fn compute_meta(&self) -> BufferViewMeta {
        let mut meta = BufferViewMeta::default();

        for decl in self.fns.values() {
            if !decl.is_entry_point {
                continue;
            }
            let mut visited: HashSet<String> = HashSet::new();
            let mut queue: VecDeque<String> = VecDeque::new();
            visited.insert(decl.name.clone());
            queue.push_back(decl.name.clone());

            while let Some(cur) = queue.pop_front() {
                if let Some(callees) = self.direct_callees.get(&cur) {
                    for callee in callees {
                        if visited.insert(callee.clone()) {
                            queue.push_back(callee.clone());
                        }
                    }
                }
            }

            for (buf_name, buf_info) in &self.module_buffers {
                if !matches!(buf_info.space, AddrSpace::Storage | AddrSpace::Uniform) {
                    continue;
                }
                let mut used = false;
                let mut max_view_size = 0u64;
                for fn_name in &visited {
                    if self
                        .direct_buf_refs
                        .get(fn_name)
                        .is_some_and(|s| s.contains(buf_name))
                    {
                        used = true;
                    }
                    if let Some(&sz) = self
                        .direct_view_sizes
                        .get(fn_name)
                        .and_then(|m| m.get(buf_name))
                    {
                        used = true;
                        max_view_size = max_view_size.max(sz);
                    }
                }
                if !used {
                    continue;
                }
                let declared = match buf_info.spec {
                    BufferSpec::SizedConst(n) => n,
                    _ => 0,
                };
                let min_size = declared.max(max_view_size);
                meta.ep_min_binding_sizes
                    .insert((decl.name.clone(), buf_name.clone()), min_size);
            }
        }

        meta
    }

    fn build_output(mut self) -> (String, BufferViewMeta, Vec<WgslMessage>) {
        let meta = self.compute_meta();
        if !self.errors.is_empty() {
            return (self.orig_source.to_string(), meta, self.errors);
        }

        // Emit lowered buffer backing types after all stores have been recorded so buffers
        // with sub-word f16 stores use atomic<u32> backing while all other buffers stay plain.
        for bv in self.module_buffers.values() {
            let is_atomic = self.helpers.atomic_bufs.contains(&bv.name)
                && (bv.space == AddrSpace::Workgroup
                    || (bv.space == AddrSpace::Storage && bv.access == AccessMode::ReadWrite));
            let elem_ty = if is_atomic { "atomic<u32>" } else { "u32" };
            let backing_ty = match (bv.space, &bv.spec) {
                (AddrSpace::Storage, _) => format!("array<{elem_ty}>"),
                (AddrSpace::Uniform, BufferSpec::SizedConst(n)) => {
                    let vec4s = n.div_ceil(16).max(1);
                    format!("array<vec4<u32>, {vec4s}u>")
                }
                (AddrSpace::Workgroup, BufferSpec::SizedConst(n)) => {
                    let words = n.div_ceil(4).max(1);
                    format!("array<{elem_ty}, {words}u>")
                }
                (
                    AddrSpace::Workgroup,
                    BufferSpec::SizedOverride {
                        expr, resolved, ..
                    },
                ) => {
                    if self.selected_entry_point.is_some() && !self.is_buffer_reachable(&bv.name) {
                        format!("array<{elem_ty}, 1u>")
                    } else if let (Some(_), Some(n)) = (self.bake_constants, resolved) {
                        let words = ((*n).max(1) as u64).div_ceil(4).max(1);
                        format!("array<{elem_ty}, {words}u>")
                    } else {
                        format!("array<{elem_ty}, ((u32({expr}) + 3u) / 4u)>")
                    }
                }
                _ => format!("array<{elem_ty}, 1u>"),
            };
            self.replacements.push((bv.ty_span.0, bv.ty_span.1, backing_ty));
        }

        self.helpers.materialize(&self.env);

        self.replacements.sort_by(|a, b| a.0.cmp(&b.0).then(b.1.cmp(&a.1)));

        let mut out = String::with_capacity(self.orig_source.len() + 1024);
        let mut cursor = 0usize;
        for (start, end, replacement) in self.replacements {
            if start < cursor {
                continue;
            }
            out.push_str(&self.orig_source[cursor..start]);
            if replacement.is_empty() {
                let mut blanked = self.orig_source[start..end].as_bytes().to_vec();
                let len = blanked.len();
                blank_preserving_newlines(&mut blanked, 0, len);
                out.push_str(&String::from_utf8_lossy(&blanked));
            } else {
                out.push_str(&replacement);
            }
            cursor = end;
        }
        out.push_str(&self.orig_source[cursor..]);

        if !self.helpers.helpers.is_empty() || !self.clone_defs.is_empty() {
            out.push('\n');
            for def in self.helpers.helpers.values() {
                if !def.is_empty() {
                    out.push_str(def);
                    out.push('\n');
                }
            }
            for def in &self.clone_defs {
                out.push_str(def);
                out.push('\n');
            }
        }

        (out, meta, self.errors)
    }
}

pub fn lower_buffer_view_source(
    source: &str,
    constants: Option<&HashMap<String, f64>>,
    entry_point: Option<&str>,
) -> (String, BufferViewMeta, Vec<WgslMessage>) {
    let scan = mask_comments_preserve_len_utf8(source);
    if !source_uses_buffer_view(&scan) {
        return (source.to_string(), BufferViewMeta::default(), Vec::new());
    }

    let f16_enabled = enable_directive_lists_extension(&scan, "f16");
    let mut lowerer = Lowerer {
        orig_source: source,
        scan,
        env: TypeEnv::new(f16_enabled, None),
        bake_constants: constants,
        selected_entry_point: entry_point.map(str::to_string),
        reachable_fns: None,
        reachable_buffers: None,
        module_buffers: HashMap::new(),
        fns: HashMap::new(),
        fn_order: Vec::new(),
        helpers: HelperGen::new(),
        clones: HashMap::new(),
        specialized_fn_names: HashSet::new(),
        clone_defs: Vec::new(),
        clone_counter: 0,
        temp_counter: 0,
        emit_validate_stubs: false,
        errors: Vec::new(),
        direct_view_sizes: HashMap::new(),
        direct_buf_refs: HashMap::new(),
        direct_callees: HashMap::new(),
        replacements: Vec::new(),
    };

    lowerer.collect_module_decls();
    if lowerer.errors.is_empty() {
        lowerer.compute_selected_reachability();
        lowerer.validate_and_resolve_override_buffers();
    }
    if lowerer.errors.is_empty() {
        lowerer.lower_all_functions();
    }
    lowerer.build_output()
}

// --- Parsing helpers ---

enum PostfixStep {
    Member(String),
    Index(String),
}

fn split_postfix_chain(s: &str) -> (&str, Vec<PostfixStep>) {
    let bytes = s.as_bytes();
    let mut i = 0usize;

    // Skip optional leading `*`.
    if i < bytes.len() && bytes[i] == b'*' {
        i = skip_ws_and_comments(bytes, i + 1);
    }

    // Consume primary expression: `( ... )` or `ident[<...>](...)` or `ident`.
    if i < bytes.len() && bytes[i] == b'(' {
        let Some(close) = find_matching_delimiter(s, i, b'(', b')') else {
            return (s, Vec::new());
        };
        i = close + 1;
    } else if let Some((_ident, ident_end)) = read_ident(s, i) {
        i = ident_end;
        let next = skip_ws_and_comments(bytes, i);
        if next < bytes.len() && bytes[next] == b'<' {
            if let Some(gt) = find_matching_angle(s, next) {
                let open = skip_ws_and_comments(bytes, gt + 1);
                if open < bytes.len() && bytes[open] == b'(' {
                    if let Some(close) = find_matching_delimiter(s, open, b'(', b')') {
                        i = close + 1;
                    }
                }
            }
        } else if next < bytes.len() && bytes[next] == b'(' {
            if let Some(close) = find_matching_delimiter(s, next, b'(', b')') {
                i = close + 1;
            }
        }
    } else {
        return (s, Vec::new());
    }

    let base_end = i;
    let mut steps = Vec::new();
    loop {
        let p = skip_ws_and_comments(bytes, i);
        if p >= bytes.len() {
            break;
        }
        if bytes[p] == b'.' {
            let m_start = skip_ws_and_comments(bytes, p + 1);
            let Some((field, field_end)) = read_ident(s, m_start) else {
                return (s, Vec::new());
            };
            steps.push(PostfixStep::Member(field.to_string()));
            i = field_end;
        } else if bytes[p] == b'[' {
            let Some(close) = find_matching_delimiter(s, p, b'[', b']') else {
                return (s, Vec::new());
            };
            steps.push(PostfixStep::Index(s[p + 1..close].trim().to_string()));
            i = close + 1;
        } else {
            return (s, Vec::new());
        }
    }

    (&s[..base_end], steps)
}

fn extend_postfix_end(s: &str, mut pos: usize) -> usize {
    let bytes = s.as_bytes();
    loop {
        let p = skip_ws_and_comments(bytes, pos);
        if p >= bytes.len() {
            return pos;
        }
        if bytes[p] == b'.' {
            let m_start = skip_ws_and_comments(bytes, p + 1);
            if let Some((_, field_end)) = read_ident(s, m_start) {
                pos = field_end;
                continue;
            }
            return pos;
        }
        if bytes[p] == b'[' {
            if let Some(close) = find_matching_delimiter(s, p, b'[', b']') {
                pos = close + 1;
                continue;
            }
            return pos;
        }
        return pos;
    }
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
                        let next = skip_ws_and_comments(bytes, j + 1);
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

fn split_top_level_args(args: &str) -> Vec<String> {
    let bytes = args.as_bytes();
    let mut out: Vec<String> = Vec::new();
    let mut depth = 0i32;
    let mut start = 0usize;
    let mut i = 0usize;

    while i < bytes.len() {
        if bytes[i] >= 0x80 {
            i = next_char_pos(args, i);
            continue;
        }
        match bytes[i] {
            b'(' | b'[' | b'{' => depth += 1,
            b')' | b']' | b'}' => depth -= 1,
            b'<' if depth == 0 => {
                if let Some(gt) = find_call_template_close(args, i) {
                    i = gt + 1;
                    continue;
                }
            }
            b',' if depth == 0 => {
                out.push(args[start..i].trim().to_string());
                start = i + 1;
            }
            _ => {}
        }
        i += 1;
    }

    out.push(args[start..].trim().to_string());
    out
}

fn is_template_close_angle(prev: &str) -> bool {
    if !prev.ends_with('>')
        || prev.ends_with(">>")
        || prev.ends_with(">=")
        || prev.ends_with("->")
    {
        return false;
    }

    let bytes = prev.as_bytes();
    let mut angle_depth = 1i32;
    let mut paren_depth = 0i32;
    let mut i = bytes.len() - 1;
    let mut lt_pos = None;

    while i > 0 {
        i -= 1;
        match bytes[i] {
            b')' | b']' => paren_depth += 1,
            b'(' | b'[' => {
                if paren_depth == 0 {
                    return false;
                }
                paren_depth -= 1;
            }
            b'>' if paren_depth == 0 => angle_depth += 1,
            b'<' if paren_depth == 0 => {
                angle_depth -= 1;
                if angle_depth == 0 {
                    lt_pos = Some(i);
                    break;
                }
            }
            b';' | b'{' | b'}' | b'=' | b'!' if paren_depth == 0 => return false,
            b'&' if paren_depth == 0 && i > 0 && bytes[i - 1] == b'&' => return false,
            b'|' if paren_depth == 0 && i > 0 && bytes[i - 1] == b'|' => return false,
            _ => {}
        }
    }

    let Some(lt) = lt_pos else {
        return false;
    };
    let Some(ident) = prev_ident_before(prev, lt) else {
        return false;
    };
    !matches!(
        ident,
        "return" | "if" | "else" | "while" | "for" | "switch" | "case" | "default"
    )
}

fn is_call_open_paren(expr: &str, open_idx: usize) -> bool {
    let prev = expr[..open_idx].trim_end();
    let Some(last_ch) = prev.chars().next_back() else {
        return false;
    };
    if last_ch == '>' {
        return is_template_close_angle(prev);
    }
    let Some(word) = prev_ident_before(expr, open_idx) else {
        return false;
    };
    !matches!(
        word,
        "return" | "if" | "else" | "while" | "for" | "switch" | "case" | "default"
    )
}

fn is_prefix_deref_position(s: &str, star_pos: usize) -> bool {
    let prev = s[..star_pos].trim_end();
    if prev.is_empty() {
        return true;
    }
    let last = prev.as_bytes()[prev.len() - 1];
    if matches!(
        last,
        b'(' | b'[' | b'{' | b',' | b';' | b'=' | b'+' | b'-' | b'*' | b'/' | b'%' | b'&' | b'|' | b'^' | b'!' | b'~' | b'<' | b'>' | b':'
    ) {
        return true;
    }
    // Check for keyword before `*` (e.g., `return *p`).
    let word_start = prev
        .char_indices()
        .rev()
        .find(|&(_, c)| !is_ident_continue_char(c))
        .map_or(0, |(idx, c)| idx + c.len_utf8());
    matches!(&prev[word_start..], "return" | "if" | "while" | "switch")
}

fn parse_leading_attrs(scan: &str, start: usize) -> (usize, Option<u32>) {
    let bytes = scan.as_bytes();
    let mut pos = start;
    let mut id_val = None;
    while pos < bytes.len() && bytes[pos] == b'@' {
        pos += 1;
        let Some((name, name_end)) = read_ident(scan, pos) else {
            break;
        };
        pos = skip_ws_and_comments(bytes, name_end);
        if pos < bytes.len() && bytes[pos] == b'(' {
            if let Some(close) = find_matching_delimiter(scan, pos, b'(', b')') {
                if name == "id" {
                    let arg = scan[pos + 1..close].trim();
                    if let Some(v) = parse_int_literal(arg) {
                        if v >= 0 && v <= u32::MAX as i128 {
                            id_val = Some(v as u32);
                        }
                    }
                }
                pos = skip_ws_and_comments(bytes, close + 1);
            }
        }
    }
    (pos, id_val)
}

fn skip_all_leading_attrs(scan: &str, start: usize) -> (usize, bool) {
    let bytes = scan.as_bytes();
    let mut pos = skip_ws_and_comments(bytes, start);
    let mut is_entry = false;
    while pos < bytes.len() && bytes[pos] == b'@' {
        pos += 1;
        let Some((name, name_end)) = read_ident(scan, pos) else {
            break;
        };
        if matches!(name, "compute" | "vertex" | "fragment") {
            is_entry = true;
        }
        pos = skip_ws_and_comments(bytes, name_end);
        if pos < bytes.len() && bytes[pos] == b'(' {
            if let Some(close) = find_matching_delimiter(scan, pos, b'(', b')') {
                pos = skip_ws_and_comments(bytes, close + 1);
            }
        }
    }
    (pos, is_entry)
}

fn strip_leading_attrs_str(s: &str) -> &str {
    let (end, _) = skip_all_leading_attrs(s, 0);
    s[end..].trim()
}

fn split_param_attrs_and_name(lhs: &str) -> (String, String) {
    let (end, _) = skip_all_leading_attrs(lhs, 0);
    (lhs[..end].trim().to_string(), lhs[end..].trim().to_string())
}

fn parse_const_decl(scan: &str, kw_end: usize) -> Option<(String, Option<String>, String, usize)> {
    let bytes = scan.as_bytes();
    let p = skip_ws_and_comments(bytes, kw_end);
    let (name, name_end) = read_ident(scan, p)?;
    let semi = find_statement_semi(scan, name_end)?;
    let rest = &scan[name_end..semi];
    let eq = find_top_level_assign_eq(rest)?;
    let ty_part = rest[..eq].trim();
    let ty = ty_part.strip_prefix(':').map(|s| s.trim().to_string());
    let rhs = rest[eq + 1..].trim().to_string();
    Some((name.to_string(), ty, rhs, semi + 1))
}

fn parse_override_decl(
    scan: &str,
    kw_end: usize,
    id: Option<u32>,
) -> Option<(OverrideDecl, usize)> {
    let bytes = scan.as_bytes();
    let p = skip_ws_and_comments(bytes, kw_end);
    let (name, name_end) = read_ident(scan, p)?;
    let semi = find_statement_semi(scan, name_end)?;
    let rest = &scan[name_end..semi];

    let (ty_part, default_expr) = if let Some(eq) = find_top_level_assign_eq(rest) {
        (rest[..eq].trim(), Some(rest[eq + 1..].trim().to_string()))
    } else {
        (rest.trim(), None)
    };
    let ty = ty_part.strip_prefix(':').map(|s| s.trim().to_string());

    Some((
        OverrideDecl {
            name: name.to_string(),
            id,
            ty,
            default_expr,
        },
        semi + 1,
    ))
}

fn parse_alias_decl(scan: &str, kw_end: usize) -> Option<(String, String, usize)> {
    let bytes = scan.as_bytes();
    let p = skip_ws_and_comments(bytes, kw_end);
    let (name, name_end) = read_ident(scan, p)?;
    let eq_pos = skip_ws_and_comments(bytes, name_end);
    if eq_pos >= bytes.len() || bytes[eq_pos] != b'=' {
        return None;
    }
    let semi = find_statement_semi(scan, eq_pos + 1)?;
    let rhs = scan[eq_pos + 1..semi].trim().to_string();
    Some((name.to_string(), rhs, semi + 1))
}

type RawStructMember = (Option<String>, Option<String>, String, String);

fn parse_struct_decl(scan: &str, kw_end: usize) -> Option<(String, Vec<RawStructMember>, usize)> {
    let bytes = scan.as_bytes();
    let p = skip_ws_and_comments(bytes, kw_end);
    let (name, name_end) = read_ident(scan, p)?;
    let open = skip_ws_and_comments(bytes, name_end);
    if open >= bytes.len() || bytes[open] != b'{' {
        return None;
    }
    let close = find_matching_delimiter(scan, open, b'{', b'}')?;
    let body = &scan[open + 1..close];

    let mut members = Vec::new();
    for entry in split_struct_members(body) {
        let entry = entry.trim();
        if entry.is_empty() {
            continue;
        }
        let Some(colon) = find_top_level_colon(entry) else {
            continue;
        };
        let lhs = entry[..colon].trim();
        let ty_str = entry[colon + 1..].trim().to_string();
        let (align_attr, size_attr, member_name) = parse_member_attrs_and_name(lhs);
        members.push((align_attr, size_attr, member_name, ty_str));
    }

    let mut end = close + 1;
    let after = skip_ws_and_comments(bytes, end);
    if after < bytes.len() && bytes[after] == b';' {
        end = after + 1;
    }
    Some((name.to_string(), members, end))
}

fn parse_member_attrs_and_name(lhs: &str) -> (Option<String>, Option<String>, String) {
    let bytes = lhs.as_bytes();
    let mut pos = skip_ws_and_comments(bytes, 0);
    let mut align_attr = None;
    let mut size_attr = None;

    while pos < bytes.len() && bytes[pos] == b'@' {
        pos += 1;
        let Some((name, name_end)) = read_ident(lhs, pos) else {
            break;
        };
        pos = skip_ws_and_comments(bytes, name_end);
        if pos < bytes.len() && bytes[pos] == b'(' {
            if let Some(close) = find_matching_delimiter(lhs, pos, b'(', b')') {
                let arg = lhs[pos + 1..close].trim().trim_end_matches(',').trim().to_string();
                if name == "align" {
                    align_attr = Some(arg);
                } else if name == "size" {
                    size_attr = Some(arg);
                }
                pos = skip_ws_and_comments(bytes, close + 1);
            }
        }
    }

    (align_attr, size_attr, lhs[pos..].trim().to_string())
}

fn find_statement_semi(s: &str, start: usize) -> Option<usize> {
    let bytes = s.as_bytes();
    let mut depth = 0i32;
    let mut i = start;
    while i < bytes.len() {
        match bytes[i] {
            b'(' | b'[' | b'{' => depth += 1,
            b')' | b']' | b'}' => depth -= 1,
            b';' if depth == 0 => return Some(i),
            _ => {}
        }
        i += 1;
    }
    None
}

fn split_struct_members(body: &str) -> Vec<&str> {
    let bytes = body.as_bytes();
    let mut out = Vec::new();
    let mut paren_depth = 0i32;
    let mut angle_depth = 0i32;
    let mut start = 0usize;
    for (i, &b) in bytes.iter().enumerate() {
        match b {
            b'(' | b'[' | b'{' => paren_depth += 1,
            b')' | b']' | b'}' => paren_depth -= 1,
            b'<' if paren_depth == 0 => angle_depth += 1,
            b'>' if paren_depth == 0 && angle_depth > 0 => angle_depth -= 1,
            b',' if paren_depth == 0 && angle_depth == 0 => {
                out.push(&body[start..i]);
                start = i + 1;
            }
            _ => {}
        }
    }
    out.push(&body[start..]);
    out
}

fn find_type_end(s: &str, start: usize, semi: usize) -> usize {
    let bytes = s.as_bytes();
    let mut paren_depth = 0i32;
    let mut angle_depth = 0i32;
    let mut i = start;
    while i < semi {
        match bytes[i] {
            b'(' | b'[' => paren_depth += 1,
            b')' | b']' => paren_depth -= 1,
            b'<' if paren_depth == 0 => angle_depth += 1,
            b'>' if paren_depth == 0 && angle_depth > 0 => angle_depth -= 1,
            b'=' if paren_depth == 0 && angle_depth == 0 => return i,
            _ => {}
        }
        i += 1;
    }
    semi
}

fn find_top_level_colon(s: &str) -> Option<usize> {
    let bytes = s.as_bytes();
    let mut paren_depth = 0i32;
    let mut angle_depth = 0i32;
    for (i, &b) in bytes.iter().enumerate() {
        match b {
            b'(' | b'[' | b'{' => paren_depth += 1,
            b')' | b']' | b'}' => paren_depth -= 1,
            b'<' if paren_depth == 0 => angle_depth += 1,
            b'>' if paren_depth == 0 && angle_depth > 0 => angle_depth -= 1,
            b':' if paren_depth == 0 && angle_depth == 0 => return Some(i),
            _ => {}
        }
    }
    None
}

fn find_top_level_assign_eq(s: &str) -> Option<usize> {
    let bytes = s.as_bytes();
    let mut depth = 0i32;
    let mut i = 0usize;
    while i < bytes.len() {
        match bytes[i] {
            b'(' | b'[' | b'{' => depth += 1,
            b')' | b']' | b'}' => depth -= 1,
            b'=' if depth == 0 => {
                let prev = if i > 0 { Some(bytes[i - 1]) } else { None };
                let next = bytes.get(i + 1).copied();
                if next != Some(b'=')
                    && !matches!(
                        prev,
                        Some(b'=' | b'!' | b'<' | b'>' | b'+' | b'-' | b'*' | b'/' | b'%' | b'&' | b'|' | b'^')
                    )
                {
                    return Some(i);
                }
            }
            _ => {}
        }
        i += 1;
    }
    None
}

fn split_assignment(stmt: &str) -> Option<(&str, &'static str, &str)> {
    const OPS: &[&str] = &[
        "<<=", ">>=", "+=", "-=", "*=", "/=", "%=", "&=", "|=", "^=", "=",
    ];
    let bytes = stmt.as_bytes();
    let mut depth = 0i32;
    let mut i = 0usize;
    while i < bytes.len() {
        if bytes[i] >= 0x80 {
            i = next_char_pos(stmt, i);
            continue;
        }
        match bytes[i] {
            b'(' | b'[' | b'{' => depth += 1,
            b')' | b']' | b'}' => depth -= 1,
            _ if depth == 0 => {
                for &op in OPS {
                    if !bytes[i..].starts_with(op.as_bytes()) {
                        continue;
                    }
                    if op == "=" {
                        let prev = if i > 0 { Some(bytes[i - 1]) } else { None };
                        let next = bytes.get(i + 1).copied();
                        if next == Some(b'=')
                            || matches!(prev, Some(b'=' | b'!' | b'<' | b'>'))
                        {
                            continue;
                        }
                    }
                    return Some((&stmt[..i], op, &stmt[i + op.len()..]));
                }
            }
            _ => {}
        }
        i += 1;
    }
    None
}

fn find_top_level_brace(s: &str, start: usize) -> Option<usize> {
    let bytes = s.as_bytes();
    let mut depth = 0i32;
    let mut i = start;
    while i < bytes.len() {
        match bytes[i] {
            b'(' | b'[' => depth += 1,
            b')' | b']' => depth -= 1,
            b'{' if depth == 0 => return Some(i),
            _ => {}
        }
        i += 1;
    }
    None
}

fn find_top_level_char_before(s: &str, start: usize, target: u8, stop: u8) -> Option<usize> {
    let bytes = s.as_bytes();
    let mut depth = 0i32;
    let mut i = start;
    while i < bytes.len() {
        match bytes[i] {
            b'(' | b'[' => depth += 1,
            b')' | b']' => depth -= 1,
            c if depth == 0 && c == target => return Some(i),
            c if depth == 0 && c == stop => return None,
            _ => {}
        }
        i += 1;
    }
    None
}

fn split_top_level_semis(s: &str) -> Vec<&str> {
    let mut out = Vec::new();
    let mut depth = 0i32;
    let mut start = 0usize;
    for (i, b) in s.bytes().enumerate() {
        match b {
            b'(' | b'[' | b'{' => depth += 1,
            b')' | b']' | b'}' => depth -= 1,
            b';' if depth == 0 => {
                out.push(&s[start..i]);
                start = i + 1;
            }
            _ => {}
        }
    }
    out.push(&s[start..]);
    out
}

fn is_buffer_view_builtin_call(s: &str) -> bool {
    let rest = if let Some(r) = s.strip_prefix("bufferArrayView") {
        r
    } else if let Some(r) = s.strip_prefix("bufferView") {
        r
    } else {
        return false;
    };
    let after = rest.trim_start();
    after.starts_with('<') || after.starts_with('(')
}

fn is_top_level_call_named(s: &str, name: &str) -> bool {
    let Some(rest) = s.strip_prefix(name) else {
        return false;
    };
    let rest = rest.trim_start();
    if !rest.starts_with('(') {
        return false;
    }
    find_matching_delimiter(rest, 0, b'(', b')')
        .is_some_and(|close| rest[close + 1..].trim().is_empty())
}

fn is_top_level_template_call_named(s: &str, name: &str) -> bool {
    let Some(rest) = s.strip_prefix(name) else {
        return false;
    };
    let rest = rest.trim_start();
    if !rest.starts_with('<') {
        return false;
    }
    let Some(gt) = find_matching_angle(rest, 0) else {
        return false;
    };
    let after = rest[gt + 1..].trim_start();
    if !after.starts_with('(') {
        return false;
    }
    find_matching_delimiter(after, 0, b'(', b')')
        .is_some_and(|close| after[close + 1..].trim().is_empty())
}

#[cfg(test)]
mod tests {
    use std::collections::HashMap;

    use naga::front::spv as spv_front;

    use crate::{bake_wgsl_with_constants, compile_with_meta, spirv_to_hlsl_with_error};

    fn assert_compiles(src: &str, label: &str) {
        let res = compile_with_meta(src);
        if let Err(ref errs) = res {
            eprintln!(
                "FAIL expected compile success for {label}:\n{src}\nerrors: {:?}",
                errs.iter().map(|m| &m.message).collect::<Vec<_>>()
            );
        }
        assert!(res.is_ok(), "expected compile success for {label}");
    }

    fn assert_fails(src: &str, label: &str) {
        let res = compile_with_meta(src);
        if res.is_ok() {
            eprintln!("FAIL expected compile failure for {label}, but succeeded:\n{src}");
        }
        assert!(res.is_err(), "expected compile failure for {label}");
    }

    fn assert_spv_and_hlsl(src: &str, label: &str) {
        let res = compile_with_meta(src);
        assert!(
            res.is_ok(),
            "expected compile success for {label}:\n{src}\nerrors: {:?}",
            res.err()
                .map(|ms| ms.into_iter().map(|m| m.message).collect::<Vec<_>>())
        );
        let words = res
            .unwrap()
            .spirv
            .unwrap_or_else(|| panic!("expected SPIR-V for {label}:\n{src}"));
        let parsed = spv_front::Frontend::new(words.iter().copied(), &spv_front::Options::default())
            .parse();
        assert!(
            parsed.is_ok(),
            "SPIR-V parse failed for {label}: {:?}",
            parsed.err()
        );
        let hlsl = spirv_to_hlsl_with_error(&words, Some("main"), Some("compute"));
        assert!(
            hlsl.is_ok(),
            "HLSL emit failed for {label}: {:?}",
            hlsl.err()
        );
    }

    #[test]
    fn buffer_type_parse_and_address_spaces() {
        // CTS shader/validation/types/buffer.spec.ts `kParseCases`
        let parse_cases: &[(&str, &str, bool)] = &[
            ("requires", "requires buffer_view;\nalias T = buffer;", true),
            ("unsized", "alias T = buffer;", true),
            ("literal", "alias T = buffer<16>;", true),
            ("literal_negative", "alias T = buffer<-1>;", false),
            ("literal_zero", "alias T = buffer<0>;", false),
            ("const", "const x = 16; alias T = buffer<x>;", true),
            ("const_negative", "const x = -1; alias T = buffer<x>;", false),
            ("const_zero", "const x = 0; alias T = buffer<x>;", false),
            (
                "const_function",
                "const x = 16; const y = 32; alias T = buffer<min(x, y)>;",
                true,
            ),
            ("override", "override x = 16; alias T = buffer<x>;", true),
            ("override_negative", "override x = -1; alias T = buffer<x>;", true),
            ("override_zero", "override x = 0; alias T = buffer<x>;", true),
            (
                "override_function",
                "override x = 16; override y = 32; alias T = buffer<max(x, y)>;",
                true,
            ),
            ("empty_template", "alias T = buffer<>;", false),
            ("missing_rparen", "alias T = buffer<16;", false),
            ("subtype", "alias T = buffer<u32>;", false),
            ("two_args", "alias T = buffer<16, 32>;", false),
            ("float_size", "alias T = buffer<16.0>;", false),
            ("bool_size", "alias T = buffer<true>;", false),
            (
                "pointer_workgroup_unsized_buffer",
                "alias T = buffer; alias PT = ptr<workgroup, T>;",
                true,
            ),
            (
                "pointer_uniform_unsized_buffer",
                "alias T = buffer; alias PT = ptr<uniform, T>;",
                true,
            ),
            (
                "pointer_storage_unsized_buffer",
                "alias T = buffer; alias PT = ptr<storage, T>;",
                true,
            ),
            (
                "pointer_workgroup_sized_buffer",
                "alias T = buffer<32>; alias PT = ptr<workgroup, T>;",
                true,
            ),
            (
                "pointer_uniform_sized_buffer",
                "alias T = buffer<32>; alias PT = ptr<uniform, T>;",
                true,
            ),
            (
                "pointer_storage_sized_buffer",
                "alias T = buffer<32>; alias PT = ptr<storage, T>;",
                true,
            ),
            (
                "pointer_workgroup_override_sized_buffer",
                "override o : i32; alias T = buffer<o>; alias PT = ptr<workgroup, T>;",
                true,
            ),
            (
                "pointer_uniform_override_sized_buffer",
                "override o : i32; alias T = buffer<o>; alias PT = ptr<uniform, T>;",
                false,
            ),
            (
                "pointer_storage_override_sized_buffer",
                "override o : i32; alias T = buffer<o>; alias PT = ptr<storage, T>;",
                false,
            ),
            ("buffer_3bytes", "alias T = buffer<3>;", false),
            ("buffer_2bytes_f16", "enable f16;\nalias T = buffer<2>;", true),
            ("buffer_2bytes_no_f16", "alias T = buffer<2>;", false),
            // Variable named `buffer` (NOT a buffer type!)
            (
                "var_named_buffer",
                "@group(0) @binding(0) var<uniform> buffer : vec4f;\n@compute @workgroup_size(1) fn main() { _ = buffer; }",
                true,
            ),
            // Disallowed composite nesting
            ("struct_member", "struct S { b : buffer<16> }", false),
            ("array_element", "alias A = array<buffer<16>, 2>;", false),
            ("return_type", "fn f() -> buffer<16> {}", false),
            ("non_ptr_param", "fn f(b : buffer<16>) {}", false),
            // pointer.spec.ts runtime arrays in uniform/workgroup
            ("ptr_uniform_runtime_array", "alias P = ptr<uniform, array<u32>>;", true),
            ("ptr_workgroup_runtime_array", "alias P = ptr<workgroup, array<u32>>;", true),
        ];

        for &(name, code, valid) in parse_cases {
            if valid {
                assert_compiles(code, name);
            } else {
                assert_fails(code, name);
            }
        }

        // CTS shader/validation/types/buffer.spec.ts `address_space`
        let valid_type_cases = [
            ("unsized", "alias T = buffer;"),
            ("literal", "alias T = buffer<16>;"),
            ("const", "const x = 16; alias T = buffer<x>;"),
            ("override", "override x = 16; alias T = buffer<x>;"),
            ("override_negative", "override x = -1; alias T = buffer<x>;"),
            ("override_zero", "override x = 0; alias T = buffer<x>;"),
            (
                "override_function",
                "override x = 16; override y = 32; alias T = buffer<max(x, y)>;",
            ),
            ("buffer_2bytes_f16", "enable f16;\nalias T = buffer<2>;"),
        ];

        for &(case_name, decl) in &valid_type_cases {
            for aspace in [
                "function",
                "private",
                "storage",
                "uniform",
                "workgroup",
                "immediate",
            ] {
                let (mvar, fvar) = match aspace {
                    "function" => ("", "var v : T;"),
                    "private" | "workgroup" | "immediate" => {
                        match aspace {
                            "private" => ("var<private> v : T;", ""),
                            "workgroup" => ("var<workgroup> v : T;", ""),
                            _ => ("var<immediate> v : T;", ""),
                        }
                    }
                    "storage" => ("@group(0) @binding(0) var<storage> v : T;", ""),
                    "uniform" => ("@group(0) @binding(0) var<uniform> v : T;", ""),
                    _ => unreachable!(),
                };
                let wgsl = format!(
                    "{decl}\n{mvar}\n@compute @workgroup_size(1)\nfn main() {{\n  {fvar}\n}}"
                );
                let mut expected = !matches!(aspace, "function" | "private" | "immediate");
                if case_name == "unsized" {
                    expected = aspace == "storage";
                } else if case_name.contains("override") {
                    expected = aspace == "workgroup";
                }
                let label = format!("address_space/{case_name}/{aspace}");
                if expected {
                    assert_compiles(&wgsl, &label);
                } else {
                    assert_fails(&wgsl, &label);
                }
            }
        }
    }

    #[test]
    fn buffer_let_and_buffer_length_validation() {
        // let.spec.ts buffer cases
        assert_fails(
            "@group(0) @binding(0) var<storage> b : buffer; fn foo() { let x : buffer = b; }",
            "let_buffer",
        );
        assert_fails(
            "@group(0) @binding(0) var<uniform> b : buffer<128>; fn foo() { let x : buffer<128> = b; }",
            "let_buffer_sized",
        );
        assert_fails(
            "override o = 16u; var<workgroup> b : buffer<o>; fn foo() { let x : buffer<o> = b; }",
            "let_buffer_override",
        );
        assert_compiles(
            "@group(0) @binding(0) var<storage> b : buffer; fn foo() { let x : ptr<storage, buffer> = &b; }",
            "let_ptr_buffer",
        );
        assert_compiles(
            "@group(0) @binding(0) var<uniform> b : buffer<128>; fn foo() { let x : ptr<uniform, buffer<128>> = &b; }",
            "let_ptr_buffer_sized",
        );
        assert_compiles(
            "override o = 16u; var<workgroup> b : buffer<o>; fn foo() { let x : ptr<workgroup, buffer<o>> = &b; }",
            "let_ptr_buffer_override",
        );

        // bufferLength.spec.ts
        assert_compiles(
            "@group(0) @binding(0) var<storage> v : buffer;\n@compute @workgroup_size(1) fn main() { _ = bufferLength(&v); }",
            "bufferLength_must_use_true",
        );
        assert_fails(
            "@group(0) @binding(0) var<storage> v : buffer;\n@compute @workgroup_size(1) fn main() { bufferLength(&v); }",
            "bufferLength_must_use_false",
        );
        assert_compiles(
            "@group(0) @binding(0) var<storage> v : buffer;\n@compute @workgroup_size(1) fn main() { let res : u32 = bufferLength(&v); }",
            "bufferLength_ret_u32",
        );
        for bad_ret in ["i32", "f32", "bool", "vec2u"] {
            assert_fails(
                &format!(
                    "@group(0) @binding(0) var<storage> v : buffer;\n@compute @workgroup_size(1) fn main() {{ let res : {bad_ret} = bufferLength(&v); }}"
                ),
                &format!("bufferLength_ret_{bad_ret}"),
            );
        }

        // Invalid cases
        for bad_call in [
            "bufferLength()",
            "bufferLength(&b, 0)",
            "bufferLength(0u)",
            "bufferLength(&v[0])",
            "bufferLength(&v)",
            "bufferLength(b)",
        ] {
            let code = format!(
                "var<workgroup> v : array<u32, 4>;\nvar<workgroup> b : buffer<128>;\n@compute @workgroup_size(1) fn main() {{ _ = {bad_call}; }}"
            );
            assert_fails(&code, bad_call);
        }
    }

    #[test]
    fn buffer_view_and_array_view_validation() {
        // must_use
        assert_compiles(
            "@group(0) @binding(0) var<storage> v : buffer;\n@compute @workgroup_size(1) fn main() { let p = bufferView<u32>(&v, 0); }",
            "bv_must_use_true",
        );
        assert_fails(
            "@group(0) @binding(0) var<storage> v : buffer;\n@compute @workgroup_size(1) fn main() { bufferView<u32>(&v, 0); }",
            "bv_must_use_false",
        );
        assert_compiles(
            "@group(0) @binding(0) var<storage> v : buffer;\n@compute @workgroup_size(1) fn main() { let p = bufferArrayView<array<u32>>(&v, 0, 64); }",
            "bav_must_use_true",
        );
        assert_fails(
            "@group(0) @binding(0) var<storage> v : buffer;\n@compute @workgroup_size(1) fn main() { bufferArrayView<array<u32>>(&v, 0, 64); }",
            "bav_must_use_false",
        );

        // return_store_type + non-ptr / mismatched type
        assert_compiles(
            "@group(0) @binding(0) var<storage> v : buffer;\n@compute @workgroup_size(1) fn main() { let res : ptr<storage, vec4u> = bufferView<vec4u>(&v, 0); }",
            "bv_ret_match",
        );
        assert_fails(
            "@group(0) @binding(0) var<storage> v : buffer;\n@compute @workgroup_size(1) fn main() { let res : vec4u = bufferView<vec4u>(&v, 0); }",
            "bv_ret_non_ptr",
        );
        assert_fails(
            "@group(0) @binding(0) var<storage> v : buffer;\n@compute @workgroup_size(1) fn main() { let res : ptr<storage, vec4f> = bufferView<vec4u>(&v, 0); }",
            "bv_ret_mismatch",
        );
        assert_fails(
            "@group(0) @binding(0) var<storage> v : buffer;\n@compute @workgroup_size(1) fn main() { let res : ptr<storage, u32> = bufferArrayView<u32>(&v, 0, 128); }",
            "bav_non_runtime",
        );
        assert_fails(
            "@group(0) @binding(0) var<storage> v : buffer;\n@compute @workgroup_size(1) fn main() { let res = bufferArrayView<array<u32, 4>>(&v, 0, 128); }",
            "bav_fixed_array",
        );

        // atomic & bool rejected in bufferView
        assert_fails(
            "@group(0) @binding(0) var<storage, read_write> v : buffer;\n@compute @workgroup_size(1) fn main() { let p = bufferView<atomic<u32>>(&v, 0); }",
            "bv_atomic_rejected",
        );
        assert_fails(
            "@group(0) @binding(0) var<storage> v : buffer;\n@compute @workgroup_size(1) fn main() { let p = bufferView<bool>(&v, 0); }",
            "bv_bool_rejected",
        );

        // offset_type & size_type
        for (expr, valid) in [
            ("0", true),
            ("0u", true),
            ("0i", true),
            ("0.0", false),
            ("0f", false),
            ("false", false),
            ("vec2u(0)", false),
            ("vec2i(0)", false),
        ] {
            let code = format!(
                "@group(0) @binding(0) var<storage> v : buffer;\n@compute @workgroup_size(1) fn main() {{ let p = bufferView<u32>(&v, {expr}); }}"
            );
            if valid {
                assert_compiles(&code, &format!("bv_off_{expr}"));
            } else {
                assert_fails(&code, &format!("bv_off_{expr}"));
            }
        }

        // Early eval errors (compile-time vs pipeline-time)
        assert_fails(
            "@group(0) @binding(0) var<storage> v : buffer<8>;\nfn foo() { let p = bufferView<vec4u>(&v, 0); }",
            "bv_too_small_for_type",
        );
        assert_fails(
            "@group(0) @binding(0) var<uniform> v : buffer<24>;\nfn foo() { let p = bufferView<vec4u>(&v, 16); }",
            "bv_too_small_const_offset",
        );
        assert_fails(
            "@group(0) @binding(0) var<uniform> v : buffer<128>;\nfn foo() { let p = bufferView<vec4u>(&v, 12); }",
            "bv_offset_unaligned",
        );
        assert_fails(
            "@group(0) @binding(0) var<uniform> v : buffer<128>;\nfn foo() { let p = bufferView<vec4u>(&v, -16); }",
            "bv_offset_negative",
        );
        assert_fails(
            "@group(0) @binding(0) var<uniform> v : buffer<28>;\nfn bar(p : ptr<uniform, buffer>) { let q = bufferView<vec4u>(p, 16); }\nfn foo() { bar(&v); }",
            "bv_through_unsized_fn",
        );

        // Pipeline-time override early eval errors
        let ov_offset_oob = "\
@group(0) @binding(0) var<uniform> v : buffer<24>;
override offset : u32;
@compute @workgroup_size(1) fn main() {
  let p = bufferView<vec4u>(&v, offset);
}";
        assert_compiles(ov_offset_oob, "ov_offset_oob_compile");
        let mut bad_consts = HashMap::new();
        bad_consts.insert("offset".to_string(), 16.0);
        assert!(
            bake_wgsl_with_constants(ov_offset_oob, bad_consts, Some("main")).is_none(),
            "override offset 16 + 16 > 24 must fail bake"
        );
        let mut ok_consts = HashMap::new();
        ok_consts.insert("offset".to_string(), 0.0);
        assert!(
            bake_wgsl_with_constants(ov_offset_oob, ok_consts, Some("main")).is_some(),
            "override offset 0 + 16 <= 24 must bake"
        );

        let ov_wg_too_small = "\
override size : u32;
var<workgroup> v : buffer<size>;
@compute @workgroup_size(1) fn main() {
  let p = bufferView<vec4u>(&v, 0);
}";
        assert_compiles(ov_wg_too_small, "ov_wg_too_small_compile");
        let mut bad_wg = HashMap::new();
        bad_wg.insert("size".to_string(), 12.0);
        assert!(
            bake_wgsl_with_constants(ov_wg_too_small, bad_wg, Some("main")).is_none(),
            "override workgroup buffer 12 < 16 must fail bake"
        );
        let mut ok_wg = HashMap::new();
        ok_wg.insert("size".to_string(), 16.0);
        assert!(
            bake_wgsl_with_constants(ov_wg_too_small, ok_wg, Some("main")).is_some(),
            "override workgroup buffer 16 >= 16 must bake"
        );

        // bufferArrayView struct stride multiple check
        assert_compiles(
            "struct S { a : vec4u, b : array<vec2u>, }\nvar<workgroup> v : buffer<256>;\nfn foo() { let p = bufferArrayView<S>(&v, 0, 24); }",
            "bav_struct_stride_ok",
        );
        assert_fails(
            "struct S { a : vec4u, b : array<vec2u>, }\nvar<workgroup> v : buffer<256>;\nfn foo() { let p = bufferArrayView<S>(&v, 0, 26); }",
            "bav_struct_stride_bad",
        );

        // Read-only write rejected
        assert_fails(
            "@group(0) @binding(0) var<storage> v : buffer;\n@compute @workgroup_size(1) fn main() { *bufferView<u32>(&v, 0) = 1u; }",
            "bv_ro_write_rejected",
        );
        assert_fails(
            "@group(0) @binding(0) var<uniform> v : buffer<16>;\n@compute @workgroup_size(1) fn main() { *bufferView<u32>(&v, 0) = 1u; }",
            "bv_uniform_write_rejected",
        );
    }

    #[test]
    fn buffer_param_matching_restrictions() {
        // Valid narrowing & unsizing
        assert_compiles(
            "@group(0) @binding(0) var<storage, read_write> b : buffer<128>;\n\
             fn f(p : ptr<storage, buffer, read_write>) {}\n\
             fn g(p : ptr<storage, buffer<64>, read_write>) {}\n\
             @compute @workgroup_size(1) fn main() { f(&b); g(&b); }",
            "narrowing_and_unsizing_valid",
        );
        // Invalid widening (64 -> 128)
        assert_fails(
            "@group(0) @binding(0) var<storage, read_write> b : buffer<64>;\n\
             fn g(p : ptr<storage, buffer<128>, read_write>) {}\n\
             @compute @workgroup_size(1) fn main() { g(&b); }",
            "widening_rejected",
        );
        // Invalid unsized -> sized
        assert_fails(
            "@group(0) @binding(0) var<storage> b : buffer;\n\
             fn g(p : ptr<storage, buffer<16>>) {}\n\
             @compute @workgroup_size(1) fn main() { g(&b); }",
            "unsized_to_sized_rejected",
        );
        // Invalid access mode mismatch (read -> read_write)
        assert_fails(
            "@group(0) @binding(0) var<storage> b : buffer;\n\
             fn g(p : ptr<storage, buffer, read_write>) {}\n\
             @compute @workgroup_size(1) fn main() { g(&b); }",
            "access_mismatch_rejected",
        );
    }

    #[test]
    fn min_binding_size_reflection_matches_spec() {
        let min_size = |src: &str, ep: &str, binding_name: &str| -> u64 {
            let res = compile_with_meta(src).expect("should compile");
            let ep_meta = res
                .entry_points
                .iter()
                .find(|e| e.name == ep)
                .expect("ep present");
            ep_meta
                .statically_used
                .iter()
                .find(|b| b.name.as_deref() == Some(binding_name))
                .expect("binding present")
                .min_binding_size
        };

        assert_eq!(
            min_size(
                "@group(0) @binding(0) var<storage> v : buffer<32>;\n@compute @workgroup_size(1) fn main() { _ = &v; }",
                "main",
                "v",
            ),
            32
        );
        assert_eq!(
            min_size(
                "@group(0) @binding(0) var<uniform> v : buffer<32>;\n@compute @workgroup_size(1) fn main() { _ = &v; }",
                "main",
                "v",
            ),
            32
        );
        // Offset does NOT count toward min_binding_size
        assert_eq!(
            min_size(
                "@group(0) @binding(0) var<storage> v : buffer;\n@compute @workgroup_size(1) fn main() { let p = bufferView<array<u32, 16>>(&v, 56); }",
                "main",
                "v",
            ),
            64
        );
        // Struct with padding (vec4u + vec2u -> 32)
        assert_eq!(
            min_size(
                "struct S { a: vec4u, b: vec2u }\n@group(0) @binding(0) var<storage, read_write> v : buffer;\n@compute @workgroup_size(1) fn main() { let x = 16u; let p = bufferView<S>(&v, x); }",
                "main",
                "v",
            ),
            32
        );
        // Runtime array view: MinTypeSize = stride(vec2u) = 8; size arg (32) ignored
        assert_eq!(
            min_size(
                "@group(0) @binding(0) var<storage> v : buffer;\n@compute @workgroup_size(1) fn main() { let p = bufferArrayView<array<vec2u>>(&v, 16, 32); }",
                "main",
                "v",
            ),
            8
        );
        // Struct ending in runtime array: offset(16) + stride(4) = 20
        assert_eq!(
            min_size(
                "struct S { a: vec4u, b: array<u32> }\n@group(0) @binding(0) var<storage> v : buffer;\n@compute @workgroup_size(1) fn main() { let p = bufferArrayView<S>(&v, 0, 64); }",
                "main",
                "v",
            ),
            20
        );
        // Per-entry-point isolation (main2 & dead foo do not inflate main)
        let multi_ep = "\
@group(0) @binding(0) var<storage, read_write> v : buffer;
@compute @workgroup_size(1) fn main() { let p = bufferView<vec2i>(&v, 16); }
@fragment fn main2() { let q = bufferView<vec4u>(&v, 32); }
fn dead_fn() { let r = bufferView<mat4x4f>(&v, 0); }";
        assert_eq!(min_size(multi_ep, "main", "v"), 8);
        assert_eq!(min_size(multi_ep, "main2", "v"), 16);

        // Helper function call propagates transitively
        let via_helper = "\
@group(0) @binding(0) var<storage, read_write> v : buffer;
@compute @workgroup_size(1) fn main() { let p = bufferView<u32>(&v, 16); foo(&v); }
fn foo(p : ptr<storage, buffer, read_write>) { let q = bufferView<vec4u>(p, 32); }";
        assert_eq!(min_size(via_helper, "main", "v"), 16);
    }

    #[test]
    fn buffer_view_execution_shapes_emit_valid_spirv_and_hlsl() {
        // 1. LHS call cases (including pointer_composite_access, swizzle_assignment, compound_assign)
        assert_spv_and_hlsl(
            "\
requires buffer_view;
struct S { member_a : f32 }
@group(0) @binding(0) var<storage, read_write> v : buffer;
var<workgroup> wg : buffer<256>;
@compute @workgroup_size(1)
fn main() {
  *bufferView<u32>(&v, 0) = 123u;
  (*bufferView<array<u32, 4>>(&v, 0))[0] = 123u;
  (*bufferView<vec4f>(&v, 0)).x = 13.3f;
  (*bufferView<S>(&v, 0)).member_a = 13.3f;
  bufferView<array<u32, 4>>(&v, 0)[0] = 123u;
  (*bufferView<vec4u>(&v, 0)).zxy = vec3u(42);
  bufferView<vec4u>(&v, 0).zxy = vec3u(42);
  *bufferView<u32>(&wg, 0) += 123u;
  (*bufferArrayView<array<u32>>(&wg, 0, 128))[0] += 123u;
  bufferArrayView<array<vec4u>>(&v, 0, 128)[0].zxy = vec3u(42);
}",
            "lhs_calls",
        );

        // 2. bufferLength + arrayLength through nested pointer parameter chains
        assert_spv_and_hlsl(
            "\
struct S_arr { a : vec4u, b : array<u32>, }
fn unsizedLength(p : ptr<storage, buffer>, gidx : u32) -> u32 {
  return arrayLength(&bufferView<S_arr>(p, offsets[gidx]).b) + bufferLength(p);
}
fn sizedLength(p : ptr<storage, buffer<128>>, gidx : u32) -> u32 {
  return unsizedLength(p, gidx);
}
@group(0) @binding(0) var<storage> v : buffer<256>;
@group(0) @binding(1) var<storage> offsets : array<u32>;
@group(0) @binding(2) var<storage, read_write> out : array<u32>;
@compute @workgroup_size(1)
fn main(@builtin(global_invocation_id) gid : vec3u) {
  out[gid.x] = sizedLength(&v, gid.x);
}",
            "array_length_functions",
        );

        // 3. Large storage buffer (128 MiB) must not create huge fixed array
        assert_spv_and_hlsl(
            "\
@group(0) @binding(0) var<storage, read_write> out : u32;
@group(0) @binding(1) var<storage> v : buffer<134217728u>;
@compute @workgroup_size(1)
fn main() {
  out = bufferLength(&v);
}",
            "max_size_storage_buffer",
        );

        // 4. f16 + matrix + nested @align/@size struct layout read/write
        assert_spv_and_hlsl(
            "\
enable f16;
struct Inner { @align(32) @size(33) x : u32 }
struct Complex {
  a : f16,
  b : vec3h,
  c : mat3x2h,
  d : Inner,
  e : array<vec2f, 2>,
}
@group(0) @binding(0) var<uniform> u : buffer<256>;
@group(0) @binding(1) var<storage, read_write> out : buffer<256>;
var<workgroup> wg : buffer<256>;
@compute @workgroup_size(1)
fn main() {
  let src = bufferView<Complex>(&u, 0);
  let mid = bufferView<Complex>(&wg, 0);
  let dst = bufferView<Complex>(&out, 0);
  *mid = *src;
  workgroupBarrier();
  *dst = *mid;
  (*dst).a = f16(42.0);
  (*dst).b.z = f16(1.0);
  (*dst).c[1][0] = f16(2.0);
}",
            "f16_matrix_struct_layout",
        );

        // 5. Mixed-type aliasing passed through user function pointer parameters (ptr_aliasing.spec.ts)
        assert_spv_and_hlsl(
            "\
enable f16;
struct PI { a : i32, b : vec2<i32> }
struct PH { a : f16, b : f32 }
@group(0) @binding(0) var<storage, read_write> A : buffer;
@group(0) @binding(1) var<storage, read_write> out : array<i32, 4>;
fn f(pi : ptr<storage, PI, read_write>, pf : ptr<storage, PH, read_write>, va : i32, vf : f32) -> PI {
  *pi = PI(va, vec2<i32>(va + 1, va + 2));
  *pf = PH(f16(vf), vf + 1.0);
  return *pi;
}
@compute @workgroup_size(1)
fn main() {
  let r = f(
    &(*bufferArrayView<array<PI>>(&A, 0u, 32u))[0],
    bufferView<PH>(&A, 0u),
    1000,
    2000.0
  );
  out[0] = r.a;
  out[1] = r.b.x;
  out[2] = r.b.y;
}",
            "mixed_type_aliasing_fn_params",
        );

        // 6. Uniformity: bufferLength & read-only bufferView are uniform
        assert_spv_and_hlsl(
            "\
@group(0) @binding(0) var<uniform> u : buffer<64>;
@group(0) @binding(1) var<storage> ro : buffer;
var<workgroup> wg : buffer<64>;
@compute @workgroup_size(1)
fn main() {
  let n = bufferLength(&ro);
  let v = *bufferView<u32>(&u, 0u);
  if (n > 0u && v > 0u) {
    workgroupBarrier();
  }
}",
            "uniformity_buffer_view",
        );

        // 7. CTS bufferView.spec.ts `array_length` with override workgroup buffer + S_arr + T_arr
        let cts_array_length = "\
struct S { a : vec4u, b : u32 }
struct T { a : u32, b : array<u32, 5> }
struct S_arr { a : vec4u, b : array<u32> }
struct T_arr { a : S, b : array<T> }
override bufferSize : u32 = 0u;
var<workgroup> v : buffer<bufferSize>;
@group(0) @binding(0) var<storage> dummy : array<u32>;
@group(0) @binding(1) var<storage> offsets : array<u32>;
@group(0) @binding(2) var<storage> sizes : array<u32>;
@group(0) @binding(3) var<storage, read_write> out : array<u32>;
override wgx : u32;
@compute @workgroup_size(wgx)
fn main(@builtin(global_invocation_id) gid : vec3u) {
  _ = dummy[0];
  if gid.x >= 4 {
    return;
  }
  let a = arrayLength(&bufferView<S_arr>(&v, offsets[gid.x]).b);
  let b = arrayLength(&bufferArrayView<T_arr>(&v, offsets[gid.x], sizes[gid.x]).b);
  out[gid.x] = a + b;
}";
        assert_compiles(cts_array_length, "cts_array_length_override_compile");
        let mut consts = HashMap::new();
        consts.insert("wgx".to_string(), 4.0);
        consts.insert("bufferSize".to_string(), 256.0);
        let baked = bake_wgsl_with_constants(cts_array_length, consts, Some("main"));
        assert!(baked.is_some(), "cts_array_length_override_bake failed");
        let words = baked.unwrap();
        assert!(
            spv_front::Frontend::new(words.iter().copied(), &spv_front::Options::default())
                .parse()
                .is_ok()
        );
        assert!(spirv_to_hlsl_with_error(&words, Some("main"), Some("compute")).is_ok());

        // 8. CTS write_layout with local variable named `ptr`, uniform read_layout, and bufferLength arithmetic
        assert_spv_and_hlsl(
            "\
enable f16;
struct Inner { x : u32, @align(32) y : u32 }
struct S_double_align { x : u32, @align(64) y : Inner }
@group(0) @binding(0) var<uniform> in_buf : buffer<256 * 4>;
@group(0) @binding(1) var<storage, read_write> out_buf : buffer<256 * 4>;
var<workgroup> wg_var : buffer<256 * 4>;
@compute @workgroup_size(1)
fn main() {
  let in_ptr = bufferView<array<vec4u, 256 / 4>>(&in_buf, 0);
  let wg_ptr = bufferView<array<vec4u, 256 / 4>>(&wg_var, 0);
  for (var i = 0; i < 256 / 4; i++) {
    (*wg_ptr)[i] = (*in_ptr)[i];
  }
  workgroupBarrier();
  let ptr = bufferArrayView<array<S_double_align>>(&wg_var, 64, bufferLength(&wg_var) - 64);
  let val = (*ptr)[0].y.y;
  let dst = bufferArrayView<array<S_double_align>>(&out_buf, 64, bufferLength(&out_buf) - 64);
  (*dst)[0].y.y = val;
}",
            "cts_read_write_layout_local_named_ptr",
        );

        // 9. CTS mixed_type_aliasing full loop + dead_other_store + mixed_sub/mixed_xor
        assert_spv_and_hlsl(
            "\
enable f16;
struct PI { a : i32, b : vec2<i32> }
struct PH { a : f16, b : f32 }
fn mixed_sub(a : PI, b : PI) -> PI {
  var r : PI;
  r.a = a.a - b.a;
  r.b[0] = a.b[0] - b.b[0];
  r.b[1] = a.b[1] - b.b[1];
  return r;
}
fn mixed_xor(a : PI, b : PI) -> PI {
  var r : PI;
  r.a = a.a ^ b.a;
  r.b[0] = a.b[0] ^ b.b[0];
  r.b[1] = a.b[1] ^ b.b[1];
  return r;
}
@group(0) @binding(0) var<storage, read_write> A : buffer<128>;
@group(0) @binding(1) var<storage, read_write> out : array<i32, 4>;
fn op(pi : ptr<storage, PI, read_write>, pf : ptr<storage, PH, read_write>, n : i32) -> PI {
  var acc = PI();
  for (var i = 0; i < n; i++) {
    *pf = PH(f16(i), f32(i) + 1.0);
    acc = mixed_xor(acc, mixed_sub(*pi, acc));
  }
  return acc;
}
@compute @workgroup_size(1)
fn main() {
  let r = op(bufferView<PI>(&A, 16u), bufferView<PH>(&A, 16u), 4);
  out[0] = r.a;
  out[1] = r.b[0];
  out[2] = r.b[1];
}",
            "cts_mixed_type_aliasing_loop",
        );
    }

    #[test]
    fn chained_swizzle_bounds_and_composition() {
        // Out-of-bounds chained swizzles must produce compile errors and never panic.
        assert_fails(
            "@group(0) @binding(0) var<storage, read_write> v : buffer;\n\
             @compute @workgroup_size(1) fn main() {\n\
               let p = bufferView<vec4u>(&v, 0u);\n\
               let a = p.xy.z;\n\
             }",
            "chained_swizzle_oob_xy_z",
        );
        assert_fails(
            "@group(0) @binding(0) var<storage, read_write> v : buffer;\n\
             @compute @workgroup_size(1) fn main() {\n\
               let p = bufferView<vec4u>(&v, 0u);\n\
               let a = p.xy.w;\n\
             }",
            "chained_swizzle_oob_xy_w",
        );
        assert_fails(
            "@group(0) @binding(0) var<storage, read_write> v : buffer;\n\
             @compute @workgroup_size(1) fn main() {\n\
               let p = bufferView<vec4u>(&v, 0u);\n\
               p.xy.z = 1u;\n\
             }",
            "chained_swizzle_oob_lhs_xy_z",
        );
        assert_fails(
            "@group(0) @binding(0) var<storage, read_write> v : buffer;\n\
             @compute @workgroup_size(1) fn main() {\n\
               let p = bufferView<vec4u>(&v, 0u);\n\
               let a = (*p).xy.w;\n\
             }",
            "chained_swizzle_oob_deref_xy_w",
        );
        assert_fails(
            "@group(0) @binding(0) var<storage, read_write> v : buffer;\n\
             @compute @workgroup_size(1) fn main() {\n\
               let p = bufferView<vec4u>(&v, 0u);\n\
               let a = p.zy.x.x;\n\
             }",
            "chained_swizzle_scalar_member_rejected",
        );
        assert_fails(
            "@group(0) @binding(0) var<storage, read_write> v : buffer;\n\
             @compute @workgroup_size(1) fn main() {\n\
               let p = bufferView<vec4u>(&v, 0u);\n\
               let a = p.zy.x[0];\n\
             }",
            "chained_swizzle_scalar_index_rejected",
        );

        // Valid chained swizzles (multi-lane and collapsed single-lane) compile to valid SPIR-V + HLSL.
        assert_spv_and_hlsl(
            "\
@group(0) @binding(0) var<storage, read_write> v : buffer;
@group(0) @binding(1) var<storage, read_write> out : vec4u;
@compute @workgroup_size(1)
fn main() {
  let p = bufferView<vec4u>(&v, 0u);
  let a : vec2u = p.zyx.yx;
  let b : u32 = p.zy.x;
  p.zyx.yx = a + vec2u(1u, 2u);
  p.zy.x = b + 3u;
  (*p).zy.x += 1u;
  out = vec4u(a.x, a.y, b, (*p).zyx.yx.x);
}",
            "chained_swizzle_valid_composition",
        );
    }

    #[test]
    fn f16_subword_stores_use_atomic_cas_backing() {
        let src = "\
enable f16;
@group(0) @binding(0) var<storage, read_write> sb : buffer;
@group(0) @binding(1) var<storage, read_write> plain_sb : buffer;
var<workgroup> wg : buffer<64>;
var<workgroup> plain_wg : buffer<64>;
@compute @workgroup_size(1)
fn main() {
  // Load before sub-word f16 store to verify load helpers also use atomicLoad.
  let prev_sb = *bufferView<u32>(&sb, 0u);
  let prev_wg = *bufferView<u32>(&wg, 0u);
  *bufferView<f16>(&sb, 0u) = f16(prev_sb);
  *bufferView<vec3<f16>>(&sb, 8u) = vec3<f16>(f16(1.0), f16(2.0), f16(3.0));
  *bufferView<f16>(&wg, 0u) = f16(prev_wg);
  *bufferView<vec3<f16>>(&wg, 8u) = vec3<f16>(f16(4.0), f16(5.0), f16(6.0));
  workgroupBarrier();
  let sb_len = bufferLength(&sb);
  *bufferView<u32>(&plain_sb, 0u) = sb_len;
  *bufferView<vec2<f16>>(&plain_sb, 4u) = vec2<f16>(f16(1.0), f16(2.0));
  *bufferView<u32>(&plain_wg, 0u) = *bufferView<u32>(&plain_sb, 0u);
}";

        let (lowered, _meta, errs) = super::lower_buffer_view_source(src, None, None);
        assert!(errs.is_empty(), "unexpected lowering errors: {errs:?}");
        assert!(
            lowered.contains("var<storage, read_write> sb : array<atomic<u32>>;"),
            "sb must use atomic<u32> backing:\n{lowered}"
        );
        assert!(
            lowered.contains("var<workgroup> wg : array<atomic<u32>, 16u>;"),
            "wg must use atomic<u32> backing:\n{lowered}"
        );
        assert!(
            lowered.contains("var<storage, read_write> plain_sb : array<u32>;"),
            "non-f16 storage buffer must stay plain array<u32>:\n{lowered}"
        );
        assert!(
            lowered.contains("var<workgroup> plain_wg : array<u32, 16u>;"),
            "non-f16 workgroup buffer must stay plain array<u32, N>:\n{lowered}"
        );
        assert!(
            lowered.contains("atomicCompareExchangeWeak(&sb["),
            "sb f16 stores must use atomicCompareExchangeWeak:\n{lowered}"
        );
        assert!(
            lowered.contains("atomicCompareExchangeWeak(&wg["),
            "wg f16 stores must use atomicCompareExchangeWeak:\n{lowered}"
        );
        assert!(
            lowered.contains("atomicLoad(&sb[") && lowered.contains("atomicLoad(&wg["),
            "atomic-backed buffers must read via atomicLoad:\n{lowered}"
        );
        assert!(
            lowered.contains("atomicStore(&sb[") && lowered.contains("atomicStore(&wg["),
            "atomic-backed buffers must write full words via atomicStore:\n{lowered}"
        );
        assert!(
            !lowered.contains("sb[_wi] =")
                && !lowered.contains("sb[_wi1] =")
                && !lowered.contains("wg[_wi] =")
                && !lowered.contains("wg[_wi1] ="),
            "atomic-backed buffers must not emit non-atomic RMW writes:\n{lowered}"
        );

        assert_spv_and_hlsl(src, "f16_subword_atomic_cas_storage_and_workgroup");

        // Compound f16 store and mat2x3<f16> store must also use atomic CAS backing.
        let compound_and_mat = "\
enable f16;
@group(0) @binding(0) var<storage, read_write> b_cmp : buffer;
@group(0) @binding(1) var<storage, read_write> b_mat : buffer;
@compute @workgroup_size(1)
fn main() {
  *bufferView<f16>(&b_cmp, 2u) += f16(1.0);
  *bufferView<mat2x3<f16>>(&b_mat, 0u) = mat2x3<f16>(vec3<f16>(f16(1.0)), vec3<f16>(f16(2.0)));
}";
        let (lowered_cm, _, errs_cm) =
            super::lower_buffer_view_source(compound_and_mat, None, None);
        assert!(errs_cm.is_empty(), "unexpected lowering errors: {errs_cm:?}");
        assert!(lowered_cm.contains("atomicCompareExchangeWeak(&b_cmp["));
        assert!(lowered_cm.contains("atomicCompareExchangeWeak(&b_mat["));
        assert_spv_and_hlsl(compound_and_mat, "f16_compound_and_mat2x3h_atomic_cas");
    }

    #[test]
    fn runtime_buffer_view_offset_evaluated_once() {
        // 1. `let p = bufferView<array<u32>>(&v, nextOffset());`
        let let_case = "\
@group(0) @binding(0) var<storage, read_write> v : buffer;
@group(0) @binding(1) var<storage, read_write> ctr : u32;
fn nextOffset () -> u32 {
  ctr = ctr + 4u;
  return ctr;
}
@compute @workgroup_size(1)
fn main() {
  let p = bufferView<array<u32>>(&v, nextOffset());
  (*p)[0] = arrayLength(p);
}";
        let (lowered_let, _, errs_let) = super::lower_buffer_view_source(let_case, None, None);
        assert!(errs_let.is_empty(), "unexpected errors: {errs_let:?}");
        assert_eq!(
            lowered_let.matches("nextOffset()").count(),
            1,
            "let bufferView must evaluate nextOffset() strictly once:\n{lowered_let}"
        );
        assert_spv_and_hlsl(let_case, "runtime_offset_once_let");

        // 2. Inline `arrayLength(bufferView<array<u32>>(&v, nextOffset()))`
        let inline_len_case = "\
@group(0) @binding(0) var<storage, read_write> v : buffer;
@group(0) @binding(1) var<storage, read_write> ctr : u32;
fn nextOffset () -> u32 {
  ctr = ctr + 4u;
  return ctr;
}
@compute @workgroup_size(1)
fn main() {
  ctr = arrayLength(bufferView<array<u32>>(&v, nextOffset()));
}";
        let (lowered_len, _, errs_len) =
            super::lower_buffer_view_source(inline_len_case, None, None);
        assert!(errs_len.is_empty(), "unexpected errors: {errs_len:?}");
        assert_eq!(
            lowered_len.matches("nextOffset()").count(),
            1,
            "inline arrayLength(bufferView(...)) must evaluate nextOffset() strictly once:\n{lowered_len}"
        );
        assert_spv_and_hlsl(inline_len_case, "runtime_offset_once_inline_array_length");

        // 3. Inline `(*bufferView<array<u32>>(&v, nextOffset()))[0]`
        let inline_idx_case = "\
@group(0) @binding(0) var<storage, read_write> v : buffer;
@group(0) @binding(1) var<storage, read_write> ctr : u32;
fn nextOffset () -> u32 {
  ctr = ctr + 4u;
  return ctr;
}
@compute @workgroup_size(1)
fn main() {
  ctr = (*bufferView<array<u32>>(&v, nextOffset()))[0];
}";
        let (lowered_idx, _, errs_idx) =
            super::lower_buffer_view_source(inline_idx_case, None, None);
        assert!(errs_idx.is_empty(), "unexpected errors: {errs_idx:?}");
        assert_eq!(
            lowered_idx.matches("nextOffset()").count(),
            1,
            "inline indexed bufferView must evaluate nextOffset() strictly once:\n{lowered_idx}"
        );
        assert_spv_and_hlsl(inline_idx_case, "runtime_offset_once_inline_index");

        // 4. Passing inline `bufferView<array<u32>>(&v, nextOffset())` to a user helper function
        let fn_arg_case = "\
@group(0) @binding(0) var<storage, read_write> v : buffer;
@group(0) @binding(1) var<storage, read_write> ctr : u32;
fn nextOffset () -> u32 {
  ctr = ctr + 4u;
  return ctr;
}
fn read_first(p : ptr<storage, array<u32>, read_write>) -> u32 {
  return (*p)[0] + arrayLength(p);
}
@compute @workgroup_size(1)
fn main() {
  ctr = read_first(bufferView<array<u32>>(&v, nextOffset()));
}";
        let (lowered_fn, _, errs_fn) = super::lower_buffer_view_source(fn_arg_case, None, None);
        assert!(errs_fn.is_empty(), "unexpected errors: {errs_fn:?}");
        assert_eq!(
            lowered_fn.matches("nextOffset()").count(),
            1,
            "inline bufferView fn arg must evaluate nextOffset() strictly once:\n{lowered_fn}"
        );
        assert_spv_and_hlsl(fn_arg_case, "runtime_offset_once_fn_arg");

        // 5. `bufferArrayView` with runtime offset and runtime size evaluates each strictly once
        let arr_view_case = "\
struct S_arr { a : vec4u, b : array<u32> }
@group(0) @binding(0) var<storage, read_write> v : buffer;
@group(0) @binding(1) var<storage, read_write> ctr : u32;
fn nextOffset () -> u32 {
  ctr = ctr + 16u;
  return ctr;
}
fn nextSize () -> u32 {
  ctr = ctr + 32u;
  return ctr;
}
@compute @workgroup_size(1)
fn main() {
  ctr = arrayLength(&bufferArrayView<S_arr>(&v, nextOffset(), nextSize()).b);
}";
        let (lowered_av, _, errs_av) = super::lower_buffer_view_source(arr_view_case, None, None);
        assert!(errs_av.is_empty(), "unexpected errors: {errs_av:?}");
        assert_eq!(
            lowered_av.matches("nextOffset()").count(),
            1,
            "bufferArrayView must evaluate nextOffset() strictly once:\n{lowered_av}"
        );
        assert_eq!(
            lowered_av.matches("nextSize()").count(),
            1,
            "bufferArrayView must evaluate nextSize() strictly once:\n{lowered_av}"
        );
        assert_spv_and_hlsl(arr_view_case, "runtime_offset_and_size_once_array_view");
    }

    #[test]
    fn inline_buffer_array_view_eval_order_and_size_preserved() {
        // 1. arrayLength(bufferArrayView<array<u32>>(&v, nextOffset(), nextSize()))
        let arr_len_case = "\
@group(0) @binding(0) var<storage, read_write> v : buffer;
@group(0) @binding(1) var<storage, read_write> ctr : u32;
fn nextOffset () -> u32 {
  ctr = ctr + 4u;
  return ctr;
}
fn nextSize () -> u32 {
  ctr = ctr + 16u;
  return ctr;
}
@compute @workgroup_size(1)
fn main() {
  ctr = arrayLength(bufferArrayView<array<u32>>(&v, nextOffset(), nextSize()));
}";
        let (lowered_al, _, errs_al) = super::lower_buffer_view_source(arr_len_case, None, None);
        assert!(errs_al.is_empty(), "unexpected errors: {errs_al:?}");
        assert_eq!(lowered_al.matches("nextOffset()").count(), 1);
        assert_eq!(lowered_al.matches("nextSize()").count(), 1);
        assert!(
            lowered_al.find("nextOffset()").unwrap() < lowered_al.find("nextSize()").unwrap(),
            "nextOffset() must precede nextSize() in arrayLength(bufferArrayView):\n{lowered_al}"
        );
        assert_spv_and_hlsl(arr_len_case, "inline_bav_array_length_order");

        // 2. Fixed struct member load & store on inline bufferArrayView preserve nextSize() after nextOffset()
        let fixed_member_case = "\
struct S { fixed_field : u32, arr : array<u32, 4>, rt : array<u32> }
@group(0) @binding(0) var<storage, read_write> v : buffer;
@group(0) @binding(1) var<storage, read_write> ctr : u32;
fn nextOffset () -> u32 {
  ctr = ctr + 4u;
  return ctr;
}
fn nextSize () -> u32 {
  ctr = ctr + 32u;
  return ctr;
}
fn nextIdx () -> u32 {
  ctr = ctr + 1u;
  return ctr;
}
@compute @workgroup_size(1)
fn main() {
  let x = (*bufferArrayView<S>(&v, nextOffset(), nextSize())).fixed_field;
  ctr = x;
}";
        let (lowered_fm, _, errs_fm) =
            super::lower_buffer_view_source(fixed_member_case, None, None);
        assert!(errs_fm.is_empty(), "unexpected errors: {errs_fm:?}");
        assert_eq!(lowered_fm.matches("nextOffset()").count(), 1);
        assert_eq!(
            lowered_fm.matches("nextSize()").count(),
            1,
            "fixed member access must not drop nextSize():\n{lowered_fm}"
        );
        assert!(
            lowered_fm.find("nextOffset()").unwrap() < lowered_fm.find("nextSize()").unwrap(),
            "nextOffset() must precede nextSize() on fixed member load:\n{lowered_fm}"
        );
        assert_spv_and_hlsl(fixed_member_case, "inline_bav_fixed_member_load");

        // Fixed member store & fixed-array index on inline bufferArrayView
        let fixed_store_and_arr = "\
struct S { fixed_field : u32, arr : array<u32, 4>, rt : array<u32> }
@group(0) @binding(0) var<storage, read_write> v : buffer;
@group(0) @binding(1) var<storage, read_write> ctr : u32;
fn nextOffset () -> u32 {
  ctr = ctr + 4u;
  return ctr;
}
fn nextSize () -> u32 {
  ctr = ctr + 32u;
  return ctr;
}
fn nextIdx () -> u32 {
  ctr = ctr + 1u;
  return ctr;
}
@compute @workgroup_size(1)
fn main() {
  (*bufferArrayView<S>(&v, nextOffset(), nextSize())).fixed_field = 7u;
  ctr = (*bufferArrayView<S>(&v, nextOffset(), nextSize())).arr[nextIdx()];
}";
        let (lowered_fs, _, errs_fs) =
            super::lower_buffer_view_source(fixed_store_and_arr, None, None);
        assert!(errs_fs.is_empty(), "unexpected errors: {errs_fs:?}");
        assert_eq!(lowered_fs.matches("nextOffset()").count(), 2);
        assert_eq!(lowered_fs.matches("nextSize()").count(), 2);
        assert_eq!(lowered_fs.matches("nextIdx()").count(), 1);
        assert!(
            lowered_fs.rfind("nextOffset()").unwrap() < lowered_fs.rfind("nextSize()").unwrap()
                && lowered_fs.rfind("nextSize()").unwrap() < lowered_fs.find("nextIdx()").unwrap(),
            "fixed array index order must be nextOffset() < nextSize() < nextIdx():\n{lowered_fs}"
        );
        assert_spv_and_hlsl(fixed_store_and_arr, "inline_bav_fixed_store_and_arr");

        // Float runtime size on fixed member access must still fail type checking
        assert_fails(
            "struct S { fixed_field : u32, rt : array<u32> }\n\
             @group(0) @binding(0) var<storage, read_write> v : buffer;\n\
             @compute @workgroup_size(1) fn main() {\n\
               let bad_sz : f32 = 32.0;\n\
               _ = (*bufferArrayView<S>(&v, 0u, bad_sz)).fixed_field;\n\
             }",
            "inline_bav_fixed_member_float_size_rejected",
        );

        // 3. Runtime-array index on inline bufferArrayView: nextOffset() < nextSize() < nextIdx()
        let rt_idx_case = "\
struct S { fixed_field : vec4u, rt : array<u32> }
@group(0) @binding(0) var<storage, read_write> v : buffer;
@group(0) @binding(1) var<storage, read_write> ctr : u32;
fn nextOffset () -> u32 {
  ctr = ctr + 16u;
  return ctr;
}
fn nextSize () -> u32 {
  ctr = ctr + 32u;
  return ctr;
}
fn nextIdx () -> u32 {
  ctr = ctr + 1u;
  return ctr;
}
@compute @workgroup_size(1)
fn main() {
  ctr = (*bufferArrayView<S>(&v, nextOffset(), nextSize())).rt[nextIdx()];
}";
        let (lowered_rt, _, errs_rt) = super::lower_buffer_view_source(rt_idx_case, None, None);
        assert!(errs_rt.is_empty(), "unexpected errors: {errs_rt:?}");
        assert_eq!(lowered_rt.matches("nextOffset()").count(), 1);
        assert_eq!(lowered_rt.matches("nextSize()").count(), 1);
        assert_eq!(lowered_rt.matches("nextIdx()").count(), 1);
        assert!(
            lowered_rt.find("nextOffset()").unwrap() < lowered_rt.find("nextSize()").unwrap()
                && lowered_rt.find("nextSize()").unwrap() < lowered_rt.find("nextIdx()").unwrap(),
            "runtime array index order must be nextOffset() < nextSize() < nextIdx():\n{lowered_rt}"
        );
        assert_spv_and_hlsl(rt_idx_case, "inline_bav_rt_idx_order");
    }

    #[test]
    fn const_index_bounds_validation_on_views() {
        let oob_cases = [
            (
                "vec4u_oob_4",
                "@group(0) @binding(0) var<storage, read_write> v : buffer;\n\
                 @compute @workgroup_size(1) fn main() {\n\
                   let p = bufferView<vec4u>(&v, 0u);\n\
                   _ = p[4];\n\
                 }",
            ),
            (
                "vec4u_oob_neg1",
                "@group(0) @binding(0) var<storage, read_write> v : buffer;\n\
                 @compute @workgroup_size(1) fn main() {\n\
                   let p = bufferView<vec4u>(&v, 0u);\n\
                   _ = p[-1];\n\
                 }",
            ),
            (
                "swizzle_xy_oob_2",
                "@group(0) @binding(0) var<storage, read_write> v : buffer;\n\
                 @compute @workgroup_size(1) fn main() {\n\
                   let p = bufferView<vec4u>(&v, 0u);\n\
                   _ = p.xy[2];\n\
                 }",
            ),
            (
                "swizzle_xy_oob_neg1",
                "@group(0) @binding(0) var<storage, read_write> v : buffer;\n\
                 @compute @workgroup_size(1) fn main() {\n\
                   let p = bufferView<vec4u>(&v, 0u);\n\
                   _ = (*p).xy[-1];\n\
                 }",
            ),
            (
                "fixed_array_oob_4",
                "@group(0) @binding(0) var<storage, read_write> v : buffer;\n\
                 @compute @workgroup_size(1) fn main() {\n\
                   let p = bufferView<array<u32, 4>>(&v, 0u);\n\
                   _ = p[4];\n\
                 }",
            ),
            (
                "fixed_array_oob_const_var",
                "const OOB = 2 + 2;\n\
                 @group(0) @binding(0) var<storage, read_write> v : buffer;\n\
                 @compute @workgroup_size(1) fn main() {\n\
                   let p = bufferView<array<u32, 4>>(&v, 0u);\n\
                   (*p)[OOB] = 1u;\n\
                 }",
            ),
            (
                "fixed_array_oob_neg1",
                "@group(0) @binding(0) var<storage, read_write> v : buffer;\n\
                 @compute @workgroup_size(1) fn main() {\n\
                   let p = bufferView<array<u32, 4>>(&v, 0u);\n\
                   _ = (*p)[-1];\n\
                 }",
            ),
            (
                "mat3x3f_col_oob_3",
                "@group(0) @binding(0) var<storage, read_write> v : buffer;\n\
                 @compute @workgroup_size(1) fn main() {\n\
                   let p = bufferView<mat3x3f>(&v, 0u);\n\
                   _ = p[3];\n\
                 }",
            ),
            (
                "mat3x3f_row_oob_3",
                "@group(0) @binding(0) var<storage, read_write> v : buffer;\n\
                 @compute @workgroup_size(1) fn main() {\n\
                   let p = bufferView<mat3x3f>(&v, 0u);\n\
                   _ = p[2][3];\n\
                 }",
            ),
            (
                "runtime_array_neg1",
                "@group(0) @binding(0) var<storage, read_write> v : buffer;\n\
                 @compute @workgroup_size(1) fn main() {\n\
                   let p = bufferView<array<u32>>(&v, 0u);\n\
                   _ = (*p)[-1];\n\
                 }",
            ),
        ];

        for (label, src) in oob_cases {
            assert_fails(src, label);
        }

        // Valid in-bounds constant indices, runtime indices, and shadowed local loop variable
        assert_spv_and_hlsl(
            "\
const i = 100;
@group(0) @binding(0) var<storage, read_write> v : buffer;
@group(0) @binding(1) var<storage, read_write> out : u32;
@compute @workgroup_size(1)
fn main(@builtin(global_invocation_id) gid : vec3u) {
  let pv = bufferView<vec4u>(&v, 0u);
  let pa = bufferView<array<u32, 4>>(&v, 16u);
  let pm = bufferView<mat3x3f>(&v, 32u);
  let pr = bufferView<array<u32>>(&v, 80u);
  let dyn_i = gid.x;
  var acc = pv[3] + pv.xy[1] + pv[dyn_i] + pa[3] + pa[dyn_i] + u32(pm[2][2]) + (*pr)[0];
  for (var i = 0u; i < 4u; i++) {
    acc += (*pa)[i];
  }
  out = acc;
}",
            "const_index_in_bounds_and_runtime_valid",
        );
    }

    #[test]
    fn for_loop_view_mutation_desugars_to_loop_continuing() {
        let loop_inc = "\
@group(0) @binding(0) var<storage, read_write> v : buffer;
@group(0) @binding(1) var<storage, read_write> out : u32;
@compute @workgroup_size(1)
fn main() {
  let p = bufferView<u32>(&v, 0u);
  var sum = 0u;
  for (var i = 0u; i < 4u; (*p)++) {
    sum += *p;
    i++;
  }
  out = sum;
}";
        let (lowered_inc, _, errs_inc) = super::lower_buffer_view_source(loop_inc, None, None);
        assert!(errs_inc.is_empty(), "unexpected errors: {errs_inc:?}");
        assert!(
            lowered_inc.contains("loop {") && lowered_inc.contains("continuing {"),
            "expected loop + continuing desugaring:\n{lowered_inc}"
        );
        assert_spv_and_hlsl(loop_inc, "for_loop_view_inc");

        let loop_compound_and_continue = "\
@group(0) @binding(0) var<storage, read_write> v : buffer;
@group(0) @binding(1) var<storage, read_write> out : u32;
@compute @workgroup_size(1)
fn main() {
  let p = bufferView<u32>(&v, 0u);
  var sum = 0u;
  for ((*p) = 0u; (*p) < 4u; (*p) += 1u) {
    if ((*p) == 2u) {
      continue;
    }
    sum += *p;
  }
  for (let q = bufferView<u32>(&v, 4u); (*q) > 0u; (*q)--) {
    sum += *q;
  }
  out = sum;
}";
        let (lowered_cmp, _, errs_cmp) =
            super::lower_buffer_view_source(loop_compound_and_continue, None, None);
        assert!(errs_cmp.is_empty(), "unexpected errors: {errs_cmp:?}");
        assert!(
            lowered_cmp.contains("loop {") && lowered_cmp.contains("continuing {"),
            "expected loop + continuing desugaring:\n{lowered_cmp}"
        );
        assert_spv_and_hlsl(loop_compound_and_continue, "for_loop_view_compound_continue_dec");
    }

    #[test]
    fn const_eval_u32_i32_scalar_conversions() {
        let min_size = |src: &str, ep: &str, binding_name: &str| -> u64 {
            let res = compile_with_meta(src).expect("should compile");
            let ep_meta = res
                .entry_points
                .iter()
                .find(|e| e.name == ep)
                .expect("ep present");
            ep_meta
                .statically_used
                .iter()
                .find(|b| b.name.as_deref() == Some(binding_name))
                .expect("binding present")
                .min_binding_size
        };

        let valid_src = "\
const F : f32 = 16.5;
@group(0) @binding(0) var<storage> b1 : buffer<u32(16.0)>;
@group(0) @binding(1) var<storage> b2 : buffer<i32(32.9)>;
@group(0) @binding(2) var<storage> b3 : buffer<u32(true) * 4>;
@group(0) @binding(3) var<storage> b4 : buffer<u32(F + 16.0)>;
@group(0) @binding(4) var<storage> b5 : buffer<u32(f32(16.9))>;
@compute @workgroup_size(1)
fn main() {
  _ = &b1;
  _ = &b2;
  _ = &b3;
  _ = &b4;
  _ = &b5;
}";
        assert_spv_and_hlsl(valid_src, "const_eval_u32_i32_conversions_valid");
        assert_eq!(min_size(valid_src, "main", "b1"), 16);
        assert_eq!(min_size(valid_src, "main", "b2"), 32);
        assert_eq!(min_size(valid_src, "main", "b3"), 4);
        assert_eq!(min_size(valid_src, "main", "b4"), 32);
        assert_eq!(min_size(valid_src, "main", "b5"), 16);

        // `u32(true)` evaluates to 1 -> fails buffer<1> alignment rule (not boolean type error)
        let (_, _, bool_align_errs) = super::lower_buffer_view_source(
            "@group(0) @binding(0) var<storage> b : buffer<u32(true)>;\n\
             @compute @workgroup_size(1) fn main() { _ = &b; }",
            None,
            None,
        );
        assert!(
            bool_align_errs
                .iter()
                .any(|e| e.message.contains("multiple of 4")),
            "expected multiple-of-4 error for buffer<u32(true)>, got: {bool_align_errs:?}"
        );

        // Override conversion `buffer<u32(ov)>` compiles and bakes cleanly
        let ov_conv = "\
override ov : f32 = 16.0;
var<workgroup> wg : buffer<u32(ov)>;
@compute @workgroup_size(1)
fn main() {
  _ = *bufferView<u32>(&wg, 0u);
}";
        assert_compiles(ov_conv, "override_u32_conv_compile");
        let mut consts = HashMap::new();
        consts.insert("ov".to_string(), 32.5);
        assert!(
            bake_wgsl_with_constants(ov_conv, consts, Some("main")).is_some(),
            "override u32(ov) bake should succeed"
        );

        // Out-of-range / invalid scalar conversions must be rejected
        assert_fails(
            "@group(0) @binding(0) var<storage> b : buffer<u32(-1.0)>;\n\
             @compute @workgroup_size(1) fn main() { _ = &b; }",
            "buffer_u32_neg_float_rejected",
        );
        assert_fails(
            "@group(0) @binding(0) var<storage> b : buffer<u32(1e30)>;\n\
             @compute @workgroup_size(1) fn main() { _ = &b; }",
            "buffer_u32_huge_float_rejected",
        );
        assert_fails(
            "@group(0) @binding(0) var<storage> b : buffer<u32(-1)>;\n\
             @compute @workgroup_size(1) fn main() { _ = &b; }",
            "buffer_u32_neg_abstract_int_rejected",
        );
        assert_fails(
            "@group(0) @binding(0) var<storage> b : buffer<i32(3000000000)>;\n\
             @compute @workgroup_size(1) fn main() { _ = &b; }",
            "buffer_i32_overflow_abstract_int_rejected",
        );
        assert_fails(
            "@group(0) @binding(0) var<storage> b : buffer<u32(false) * 4>;\n\
             @compute @workgroup_size(1) fn main() { _ = &b; }",
            "buffer_u32_false_zero_rejected",
        );
    }

    #[test]
    fn utf8_identifiers_and_comments_do_not_panic() {
        let src = "\
// UTF-8 comment: π + α
/* block comment with π and α */
@group(0) @binding(0) var<storage, read_write> v : buffer;
@group(0) @binding(1) var<storage, read_write> out : u32;
@compute @workgroup_size(1)
fn main() {
  let π = 4u;
  let α = 4u;
  let p = bufferView<u32>(&v, π + α);
  *p = π;
  out = *p + α;
}";
        let (lowered, _, errs) = super::lower_buffer_view_source(src, None, None);
        assert!(errs.is_empty(), "unexpected lowering errors: {errs:?}");
        assert!(
            lowered.contains("let π = 4u;")
                && lowered.contains("let α = 4u;")
                && lowered.contains("π + α")
                && lowered.contains("(π)"),
            "UTF-8 identifiers should be preserved intact:\n{lowered}"
        );

        let module = naga::front::wgsl::parse_str(&lowered)
            .unwrap_or_else(|e| panic!("Naga WGSL parse failed for lowered UTF-8 shader:\n{lowered}\n{e:?}"));
        let mut validator = naga::valid::Validator::new(
            naga::valid::ValidationFlags::all(),
            naga::valid::Capabilities::all(),
        );
        let info = validator
            .validate(&module)
            .unwrap_or_else(|e| panic!("Naga validation failed for lowered UTF-8 shader:\n{lowered}\n{e:?}"));
        let spv_words = naga::back::spv::write_vec(
            &module,
            &info,
            &naga::back::spv::Options::default(),
            None,
        )
        .expect("SPIR-V emit should succeed for lowered UTF-8 shader");
        let hlsl = spirv_to_hlsl_with_error(&spv_words, Some("main"), Some("compute"));
        assert!(
            hlsl.is_ok(),
            "HLSL emit failed for lowered UTF-8 shader: {:?}",
            hlsl.err()
        );
        let full = compile_with_meta(src);
        assert!(
            full.is_ok(),
            "full compile_with_meta failed on UTF-8 shader: {:?}",
            full.err()
        );
    }

    #[test]
    fn struct_align_size_select_and_unresolved_layout_error() {
        let valid_select_size = "\
struct S {
  @size(select(4u, 16u, true)) a : u32,
  b : u32,
}
struct A {
  x : u32,
  @align(select(8u, 16u, 1 < 2)) y : u32,
}
@group(0) @binding(0) var<storage, read_write> v : buffer;
@group(0) @binding(1) var<storage, read_write> out : u32;
@compute @workgroup_size(1)
fn main() {
  let ps = bufferView<S>(&v, 0u);
  let pa = bufferView<A>(&v, 32u);
  let s = *ps;
  let a = *pa;
  out = s.a + s.b + a.x + a.y;
}";
        let (lowered, _, errs) = super::lower_buffer_view_source(valid_select_size, None, None);
        assert!(errs.is_empty(), "unexpected lowering errors: {errs:?}");
        assert!(
            lowered.contains("_off + 16u"),
            "expected struct member offset `+ 16u` in generated loader:\n{lowered}"
        );
        assert_spv_and_hlsl(valid_select_size, "struct_size_and_align_select_valid");

        let unresolved_size = "\
struct Bad {
  @size(unknown_const_fn()) a : u32,
  b : u32,
}
@group(0) @binding(0) var<storage, read_write> v : buffer;
@compute @workgroup_size(1)
fn main() {
  let p = bufferView<Bad>(&v, 0u);
  _ = (*p).b;
}";
        let (_, _, bad_errs) = super::lower_buffer_view_source(unresolved_size, None, None);
        assert!(
            !bad_errs.is_empty(),
            "expected layout error for unresolved @size in bufferView<Bad>"
        );
        assert_fails(unresolved_size, "unresolved_struct_size_rejected");

        let unresolved_nested = "\
struct Inner {
  @align(unknown_const_fn()) a : u32,
}
struct Outer {
  inner : Inner,
  tail : u32,
}
@group(0) @binding(0) var<storage, read_write> v : buffer;
@compute @workgroup_size(1)
fn main() {
  let p = bufferView<array<Outer, 2>>(&v, 0u);
  _ = (*p)[0].tail;
}";
        assert_fails(unresolved_nested, "unresolved_nested_struct_align_rejected");
    }

    #[test]
    fn call_with_view_deref_preserves_parentheses() {
        let src = "\
struct Pair {
  x : u32,
  y : u32,
}
fn helper(v : u32) -> Pair {
  return Pair(v, v + 1u);
}
@group(0) @binding(0) var<storage, read_write> v : buffer;
@group(0) @binding(1) var<storage, read_write> out : u32;
@compute @workgroup_size(1)
fn main() {
  let p = bufferView<u32>(&v, 0u);
  let pf = bufferView<f32>(&v, 4u);
  let ps = bufferView<Pair>(&v, 8u);
  let a = u32(*p);
  let b = f32(*p);
  let c = vec4<u32>(*p);
  let d = helper(*p).x;
  let e = (*ps).x;
  let cmp = select(0u, 1u, a > (*ps).x);
  out = a + u32(b) + c.x + d + e + cmp + u32(*pf);
}";
        assert_spv_and_hlsl(src, "call_with_view_deref_preserves_parens");
    }

    #[test]
    fn uncalled_buffer_param_fn_semantic_validation() {
        assert_fails(
            "fn dead(p : ptr<storage, buffer, read_write>) {\n\
               let x : u32 = false;\n\
             }",
            "uncalled_buffer_param_fn_invalid_type_rejected",
        );

        assert_fails(
            "fn dead_view_mismatch(p : ptr<storage, buffer, read_write>) {\n\
               let v = bufferView<array<u32>>(p, 0u);\n\
               let bad : f32 = (*v)[0];\n\
             }",
            "uncalled_buffer_param_fn_view_elem_mismatch_rejected",
        );

        assert_compiles(
            "fn ok(p : ptr<storage, buffer, read_write>) -> u32 {\n\
               let q = bufferView<u32>(p, 0);\n\
               return (*q);\n\
             }",
            "uncalled_buffer_param_fn_valid_compiles",
        );

        assert_spv_and_hlsl(
            "@group(0) @binding(0) var<storage, read_write> out : u32;\n\
             fn ok_rt(p : ptr<storage, buffer, read_write>) -> u32 {\n\
               let v = bufferView<array<u32>>(p, 0u);\n\
               (*v)[0] = 1u;\n\
               return (*v)[0] + arrayLength(v) + bufferLength(p);\n\
             }\n\
             @compute @workgroup_size(1)\n\
             fn main() { out = 1u; }",
            "uncalled_buffer_param_fn_valid_with_ep_spirv_hlsl",
        );
    }

    #[test]
    fn const_eval_respects_lexical_scope_shadowing_and_local_const() {
        // Module `const C = 3` shadowed by local `let C = 4u` must NOT be rejected as misaligned.
        assert_spv_and_hlsl(
            "const C = 3;\n\
             @group(0) @binding(0) var<storage, read_write> v : buffer;\n\
             @group(0) @binding(1) var<storage, read_write> out : u32;\n\
             @compute @workgroup_size(1)\n\
             fn main() {\n\
               let C = 4u;\n\
               let p = bufferView<u32>(&v, C);\n\
               out = *p;\n\
             }",
            "shadowed_module_const_by_local_let_valid",
        );

        // Local `const C = 4` shadowing module `const C = 3` is aligned and valid.
        assert_spv_and_hlsl(
            "const C = 3;\n\
             @group(0) @binding(0) var<storage, read_write> v : buffer;\n\
             @group(0) @binding(1) var<storage, read_write> out : u32;\n\
             @compute @workgroup_size(1)\n\
             fn main() {\n\
               const C = 4;\n\
               let p = bufferView<u32>(&v, C);\n\
               out = *p;\n\
             }",
            "shadowed_module_const_by_local_const_valid",
        );

        // Local `const idx = 4` on `vec4u` must be rejected as out-of-bounds.
        assert_fails(
            "@group(0) @binding(0) var<storage, read_write> v : buffer;\n\
             @compute @workgroup_size(1)\n\
             fn main() {\n\
               const idx = 4;\n\
               let p = bufferView<vec4u>(&v, 0u);\n\
               _ = (*p)[idx];\n\
             }",
            "local_const_oob_vec4u_index_rejected",
        );

        // Local `const off = 3` in `bufferView<u32>(&v, off)` must be rejected as misaligned.
        assert_fails(
            "@group(0) @binding(0) var<storage, read_write> v : buffer;\n\
             @compute @workgroup_size(1)\n\
             fn main() {\n\
               const off = 3;\n\
               let p = bufferView<u32>(&v, off);\n\
               _ = *p;\n\
             }",
            "local_const_misaligned_offset_rejected",
        );
    }

    #[test]
    fn pipeline_override_validation_scoped_to_selected_entry_point() {
        let src = "\
override bad_off : u32 = 3u;
override bad_sz : u32 = 3u;
var<workgroup> bad_wg : buffer<bad_sz>;
@group(0) @binding(0) var<storage, read_write> v : buffer;
@compute @workgroup_size(1)
fn ep_good() {
  *bufferView<u32>(&v, 0u) = 42u;
}
@compute @workgroup_size(1)
fn ep_bad_off() {
  *bufferView<u32>(&v, bad_off) = 1u;
}
@compute @workgroup_size(1)
fn ep_bad_wg() {
  *bufferView<u32>(&bad_wg, 0u) = 2u;
}";
        assert_compiles(src, "ep_scoped_override_module_compile");

        let consts = HashMap::new();

        let (_, _, good_errs) =
            super::lower_buffer_view_source(src, Some(&consts), Some("ep_good"));
        assert!(
            good_errs.is_empty(),
            "expected ep_good lowering to ignore unreachable override errors: {good_errs:?}"
        );

        let baked_good = bake_wgsl_with_constants(src, consts.clone(), Some("ep_good"));
        assert!(
            baked_good.is_some(),
            "expected ep_good pipeline bake to succeed"
        );
        let words = baked_good.unwrap();
        let parsed =
            spv_front::Frontend::new(words.iter().copied(), &spv_front::Options::default()).parse();
        assert!(
            parsed.is_ok(),
            "ep_good SPIR-V parse failed: {:?}",
            parsed.err()
        );

        let (_, _, bad_off_errs) =
            super::lower_buffer_view_source(src, Some(&consts), Some("ep_bad_off"));
        assert!(
            !bad_off_errs.is_empty(),
            "expected ep_bad_off lowering to reject misaligned override offset"
        );
        assert!(
            bake_wgsl_with_constants(src, consts.clone(), Some("ep_bad_off")).is_none(),
            "expected ep_bad_off pipeline bake to fail"
        );

        let (_, _, bad_wg_errs) =
            super::lower_buffer_view_source(src, Some(&consts), Some("ep_bad_wg"));
        assert!(
            !bad_wg_errs.is_empty(),
            "expected ep_bad_wg lowering to reject misaligned override workgroup buffer size"
        );
        assert!(
            bake_wgsl_with_constants(src, consts, Some("ep_bad_wg")).is_none(),
            "expected ep_bad_wg pipeline bake to fail"
        );

        // Module-wide constant errors in unselected entry points must still fail.
        let const_err_src = "\
@group(0) @binding(0) var<storage, read_write> v : buffer;
@compute @workgroup_size(1)
fn ep_good() {
  *bufferView<u32>(&v, 0u) = 42u;
}
@compute @workgroup_size(1)
fn ep_const_bad() {
  *bufferView<u32>(&v, 3u) = 1u;
}";
        let (_, _, const_errs) =
            super::lower_buffer_view_source(const_err_src, Some(&HashMap::new()), Some("ep_good"));
        assert!(
            !const_errs.is_empty(),
            "module-wide constant error in unselected entry point must still be rejected"
        );
    }

    #[test]
    fn swizzle_write_validates_rhs_type_and_width() {
        assert_fails(
            "@group(0) @binding(0) var<storage, read_write> v : buffer;\n\
             @compute @workgroup_size(1) fn main() {\n\
               let p = bufferView<vec4u>(&v, 0u);\n\
               (*p).xy = vec3u(1u, 2u, 3u);\n\
             }",
            "swizzle_assign_wrong_width_rejected",
        );

        assert_fails(
            "@group(0) @binding(0) var<storage, read_write> v : buffer;\n\
             @compute @workgroup_size(1) fn main() {\n\
               let p = bufferView<vec4u>(&v, 0u);\n\
               (*p).xy = vec2f(1.0, 2.0);\n\
             }",
            "swizzle_assign_wrong_scalar_type_rejected",
        );

        assert_fails(
            "@group(0) @binding(0) var<storage, read_write> v : buffer;\n\
             @compute @workgroup_size(1) fn main() {\n\
               let p = bufferView<vec4u>(&v, 0u);\n\
               (*p).xy += vec3u(1u, 2u, 3u);\n\
             }",
            "swizzle_compound_wrong_width_rejected",
        );

        assert_fails(
            "@group(0) @binding(0) var<storage, read_write> v : buffer;\n\
             @compute @workgroup_size(1) fn main() {\n\
               let p = bufferView<vec4u>(&v, 0u);\n\
               (*p).xy += vec2f(1.0, 2.0);\n\
             }",
            "swizzle_compound_wrong_scalar_type_rejected",
        );

        assert_spv_and_hlsl(
            "@group(0) @binding(0) var<storage, read_write> v : buffer;\n\
             @compute @workgroup_size(1) fn main() {\n\
               let p = bufferView<vec4u>(&v, 0u);\n\
               (*p).xy = vec2u(1u, 2u);\n\
               (*p).zw = vec2(3, 4);\n\
               (*p).xy += 1u;\n\
               (*p).xy += vec2u(3u, 4u);\n\
               (*p).xy *= 2u;\n\
               (*p).zw += 1;\n\
             }",
            "swizzle_write_valid_types_and_compound_ops",
        );
    }

    #[test]
    fn local_view_names_with_builtin_prefix_resolve_normally() {
        assert_spv_and_hlsl(
            "@group(0) @binding(0) var<storage, read_write> v : buffer;\n\
             @compute @workgroup_size(1) fn main() {\n\
               let bufferViewPtr = bufferView<u32>(&v, 0u);\n\
               let bufferArrayViewPtr = bufferArrayView<array<u32>>(&v, 4u, 16u);\n\
               let bufferLengthVal = bufferLength(&v);\n\
               *bufferViewPtr = (*bufferArrayViewPtr)[0] + bufferLengthVal;\n\
             }",
            "local_view_names_with_builtin_prefix",
        );
    }

    #[test]
    fn invalid_array_length_on_buffer_rejected() {
        let direct_arr_len = "\
@group(0) @binding(0) var<storage> b : buffer;
@group(0) @binding(1) var<storage, read_write> out : u32;
@compute @workgroup_size(1)
fn main() {
  out = arrayLength(&b);
}";
        let (_, _, errs) = super::lower_buffer_view_source(direct_arr_len, None, None);
        assert!(
            errs.iter().any(|e| e.message.contains("bufferLength")),
            "expected arrayLength-on-buffer error, got: {errs:?}"
        );
        assert_fails(direct_arr_len, "array_length_on_buffer_ref_rejected");

        assert_fails(
            "@group(0) @binding(0) var<storage> b : buffer;\n\
             @group(0) @binding(1) var<storage, read_write> out : u32;\n\
             @compute @workgroup_size(1) fn main() {\n\
               let p = &b;\n\
               out = arrayLength(p);\n\
             }",
            "array_length_on_local_buffer_ptr_rejected",
        );

        assert_fails(
            "fn bad_len(p : ptr<storage, buffer>) -> u32 {\n\
               return arrayLength(p);\n\
             }",
            "array_length_on_buffer_param_rejected",
        );

        assert_fails(
            "@group(0) @binding(0) var<storage, read_write> b : buffer;\n\
             @group(0) @binding(1) var<storage, read_write> out : u32;\n\
             @compute @workgroup_size(1) fn main() {\n\
               out = atomicLoad(&b);\n\
             }",
            "atomic_load_on_buffer_ref_rejected",
        );

        assert_fails(
            "@group(0) @binding(0) var<storage> b : buffer;\n\
             @group(0) @binding(1) var<storage, read_write> out : u32;\n\
             @compute @workgroup_size(1) fn main() {\n\
               out = (&b)[0];\n\
             }",
            "index_on_buffer_ref_rejected",
        );

        assert_spv_and_hlsl(
            "@group(0) @binding(0) var<storage> b : buffer;\n\
             @group(0) @binding(1) var<storage, read_write> out : u32;\n\
             @compute @workgroup_size(1) fn main() {\n\
               _ = &b;\n\
               let p = &b;\n\
               _ = p;\n\
               out = bufferLength(&b) + bufferLength(p);\n\
             }",
            "valid_buffer_length_and_phony_ref",
        );
    }

    #[test]
    fn nested_template_call_args_and_comparisons_split_correctly() {
        let src = "\
fn read(p : ptr<storage, array<u32, 4>>) -> u32 {
  return (*p)[0] + (*p)[3];
}
fn cmp2(a : bool, b : bool) -> u32 {
  return select(0u, 1u, a && b);
}
@group(0) @binding(0) var<storage> b : buffer;
@group(0) @binding(1) var<storage, read_write> out : u32;
@compute @workgroup_size(1)
fn main() {
  let x = 1u;
  let y = 2u;
  let z = 3u;
  let r = read(bufferView<array<u32, 4>>(&b, 0u));
  let c1 = cmp2(1u < 2u, 3u > 2u);
  let c2 = cmp2(x < y, y < z);
  let c3 = cmp2((x < y), z > y);
  out = r + c1 + c2 + c3;
}";
        assert_spv_and_hlsl(src, "nested_template_call_args_and_comparisons");
    }

    #[test]
    fn reachability_ignores_local_shadow_of_override_buffer() {
        let src = "\
override bad_sz : u32 = 3u;
var<workgroup> b : buffer<bad_sz>;
@group(0) @binding(0) var<storage, read_write> out : u32;
@compute @workgroup_size(1)
fn ep_good() {
  let b = 0u;
  var acc = b;
  for (var b = 0u; b < 2u; b++) {
    acc += b;
  }
  out = acc;
}
@compute @workgroup_size(1)
fn ep_uses_b() {
  out = bufferLength(&b);
}";
        let consts = HashMap::new();
        let (_, _, good_errs) =
            super::lower_buffer_view_source(src, Some(&consts), Some("ep_good"));
        assert!(
            good_errs.is_empty(),
            "expected ep_good to ignore shadowed override buffer `b`, got: {good_errs:?}"
        );

        let baked = bake_wgsl_with_constants(src, consts.clone(), Some("ep_good"));
        assert!(baked.is_some(), "expected ep_good pipeline bake to succeed");
        let words = baked.unwrap();
        let parsed =
            spv_front::Frontend::new(words.iter().copied(), &spv_front::Options::default()).parse();
        assert!(
            parsed.is_ok(),
            "ep_good SPIR-V parse failed: {:?}",
            parsed.err()
        );

        let (_, _, bad_errs) =
            super::lower_buffer_view_source(src, Some(&consts), Some("ep_uses_b"));
        assert!(
            !bad_errs.is_empty(),
            "expected ep_uses_b to reject invalid override buffer `b`"
        );
    }

    #[test]
    fn unsigned_complement_uses_u32_width() {
        let src = "\
@group(0) @binding(0) var<storage> b : buffer<~0xfffffffbu * 4u>;
@group(0) @binding(1) var<storage> b2 : buffer<~u32(0xfffffffb) * 4u>;
@group(0) @binding(2) var<storage> b3 : buffer<u32(~0xfffffffbu) * 4u>;
@compute @workgroup_size(1)
fn main() {
  _ = &b;
  _ = &b2;
  _ = &b3;
}";
        assert_spv_and_hlsl(src, "unsigned_complement_u32_width");

        let res = compile_with_meta(src).expect("should compile");
        let ep_meta = res
            .entry_points
            .iter()
            .find(|e| e.name == "main")
            .expect("ep present");
        for name in ["b", "b2", "b3"] {
            let min_size = ep_meta
                .statically_used
                .iter()
                .find(|b| b.name.as_deref() == Some(name))
                .expect("binding present")
                .min_binding_size;
            assert_eq!(min_size, 16, "expected min_binding_size 16 for `{name}`");
        }
    }

    #[test]
    fn unused_f16_buffer_view_requires_enable_f16() {
        let direct_f16 = "\
@group(0) @binding(0) var<storage> b : buffer;
@compute @workgroup_size(1)
fn main() {
  let p = bufferView<f16>(&b, 0u);
}";
        let (_, _, direct_errs) = super::lower_buffer_view_source(direct_f16, None, None);
        assert!(
            direct_errs
                .iter()
                .any(|e| e.message.contains("enable f16;")),
            "expected `enable f16;` error for direct f16 view, got: {direct_errs:?}"
        );
        assert_fails(direct_f16, "unused_direct_f16_view_without_enable_rejected");

        let struct_f16 = "\
struct S { h : f16 }
@group(0) @binding(0) var<storage> b : buffer;
@compute @workgroup_size(1)
fn main() {
  let q = bufferView<S>(&b, 0u);
}";
        let (_, _, struct_errs) = super::lower_buffer_view_source(struct_f16, None, None);
        assert!(
            struct_errs
                .iter()
                .any(|e| e.message.contains("enable f16;")),
            "expected `enable f16;` error for struct f16 view, got: {struct_errs:?}"
        );
        assert_fails(struct_f16, "unused_struct_f16_view_without_enable_rejected");

        let enabled_f16 = "\
enable f16;
struct S { h : f16 }
@group(0) @binding(0) var<storage> b : buffer;
@compute @workgroup_size(1)
fn main() {
  let p = bufferView<f16>(&b, 0u);
  let q = bufferView<S>(&b, 0u);
}";
        assert_spv_and_hlsl(enabled_f16, "unused_f16_views_with_enable_f16_valid");
    }

    #[test]
    fn let_buffer_ptr_type_exact_match() {
        // Exact matches: sized, const-expr sized, signed/unsigned equal, unsized, override, storage read/read_write.
        assert_compiles(
            "@group(0) @binding(0) var<uniform> b : buffer<128>; fn foo() { let x : ptr<uniform, buffer<128>> = &b; }",
            "let_uniform_buffer_same_size",
        );
        assert_compiles(
            "@group(0) @binding(0) var<uniform> b : buffer<128u>; fn foo() { let x : ptr<uniform, buffer<64i + 64i>> = &b; }",
            "let_uniform_buffer_const_expr_size",
        );
        assert_compiles(
            "@group(0) @binding(0) var<storage> b : buffer; fn foo() { let x : ptr<storage, buffer> = &b; }",
            "let_storage_buffer_unsized",
        );
        assert_compiles(
            "@group(0) @binding(0) var<storage> b : buffer<128>; fn foo() { let x : ptr<storage, buffer<128>, read> = &b; }",
            "let_storage_buffer_explicit_read",
        );
        assert_compiles(
            "@group(0) @binding(0) var<storage, read_write> b : buffer<128>; fn foo() { let x : ptr<storage, buffer<128>, read_write> = &b; }",
            "let_storage_buffer_read_write",
        );
        assert_compiles(
            "override o = 16u; var<workgroup> b : buffer<o>; fn foo() { let x : ptr<workgroup, buffer<o>> = &b; }",
            "let_workgroup_buffer_same_override",
        );
        // Re-binding an unsized buffer parameter inside a specialized function keeps its declared unsized type.
        assert_compiles(
            "@group(0) @binding(0) var<uniform> b : buffer<128>;\nfn bar(p : ptr<uniform, buffer>) -> u32 { let x : ptr<uniform, buffer> = p; return bufferLength(x); }\n@compute @workgroup_size(1) fn main() { _ = bar(&b); }",
            "let_from_unsized_buffer_param_in_specialized_fn",
        );

        // CTS decl,let:initializer failures: no implicit buffer pointer conversion on `let`.
        assert_fails(
            "@group(0) @binding(0) var<uniform> b : buffer<128>; fn foo() { let x : ptr<uniform, buffer> = &b; }",
            "let_buffer_mismatch_sized_to_unsized",
        );
        assert_fails(
            "@group(0) @binding(0) var<uniform> b : buffer<128>; fn foo() { let x : ptr<uniform, buffer<64>> = &b; }",
            "let_buffer_smaller_size",
        );
        assert_fails(
            "@group(0) @binding(0) var<uniform> b : buffer<128>; fn foo() { let x : ptr<uniform, buffer<256>> = &b; }",
            "let_buffer_larger_size",
        );
        assert_fails(
            "@group(0) @binding(0) var<storage> b : buffer; fn foo() { let x : ptr<storage, buffer<128>> = &b; }",
            "let_buffer_unsized_to_sized",
        );
        assert_fails(
            "override o1 : u32; override o2 : u32; var<workgroup> b : buffer<o2>; fn foo() { let p : ptr<workgroup, buffer<o1>> = &b; }",
            "let_buffer_mismatched_overrides",
        );
        assert_fails(
            "@group(0) @binding(0) var<uniform> b : buffer<128>;\nfn bar(p : ptr<uniform, buffer>) { let x : ptr<uniform, buffer<128>> = p; }\n@compute @workgroup_size(1) fn main() { bar(&b); }",
            "let_from_unsized_param_to_sized_rejected",
        );

        // Address space, access mode, non-pointer, and invalid alias mismatches.
        assert_fails(
            "@group(0) @binding(0) var<uniform> b : buffer<128>; fn foo() { let x : ptr<storage, buffer<128>> = &b; }",
            "let_buffer_addrspace_mismatch",
        );
        assert_fails(
            "@group(0) @binding(0) var<storage, read_write> b : buffer<128>; fn foo() { let x : ptr<storage, buffer<128>, read> = &b; }",
            "let_buffer_access_mismatch_explicit",
        );
        assert_fails(
            "@group(0) @binding(0) var<storage, read_write> b : buffer<128>; fn foo() { let x : ptr<storage, buffer<128>> = &b; }",
            "let_buffer_access_mismatch_default",
        );
        assert_fails(
            "@group(0) @binding(0) var<uniform> b : buffer<128>; fn foo() { let x : u32 = &b; }",
            "let_buffer_non_ptr_type",
        );
        assert_fails(
            "@group(0) @binding(0) var<uniform> b : buffer<128>; fn foo() { let x : ptr<uniform, u32> = &b; }",
            "let_buffer_non_buffer_ptr_type",
        );
        assert_fails(
            "alias BadPtr = ptr<uniform, buffer<128>, read>;\n@group(0) @binding(0) var<uniform> b : buffer<128>; fn foo() { let x : BadPtr = &b; }",
            "let_buffer_invalid_alias_access_mode",
        );
        assert_fails(
            "@group(0) @binding(0) var<uniform> b : buffer<128>; fn foo() { let x : ptr<uniform, u32, read> = &b; }",
            "let_buffer_invalid_non_buffer_ptr_access_mode",
        );
    }
}
