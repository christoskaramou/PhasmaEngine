use std::cell::RefCell;
use std::collections::HashMap;
use std::ffi::{c_char, c_void, CStr, CString};
use std::ptr;
use std::slice;

use crate::{
    bake_wgsl_with_constants_ex, compile_with_meta, install_panic_suppression,
    spirv_to_hlsl_with_options, BindingRef, EntryPointMeta, OverrideInfo, WgslCompileResult,
    WgslMessage,
};

// Every raw-pointer read below sits in an `unsafe fn` whose `# Safety` contract the C++ caller
// upholds; the `nosec` markers cover a scanner that flags the inner `unsafe` blocks regardless.
thread_local! {
    static LAST_SPIRV_TO_HLSL_ERROR: RefCell<CString> = RefCell::new(CString::new("").unwrap());
}

#[repr(C)]
#[derive(Clone, Copy)]
pub struct NagaBindingView {
    pub group: u32,
    pub binding: u32,
    pub name: *const c_char,
    pub kind: *const c_char,
    pub format: *const c_char,
    pub access: *const c_char,
    pub min_binding_size: u64,
}

#[repr(C)]
#[derive(Clone, Copy)]
pub struct NagaEntryPointView {
    pub name: *const c_char,
    pub stage: *const c_char,
    pub statically_used: *const NagaBindingView,
    pub statically_used_count: usize,
    pub immediate_size: u32,
    pub immediate_slots: u64,
    pub uses_workgroup_index: bool,
    pub uses_global_invocation_index: bool,
    pub required_subgroup_size: u32,
    pub has_subgroup_size_attr: bool,
}

#[repr(C)]
#[derive(Clone, Copy)]
pub struct NagaOverrideView {
    pub identifier: *const c_char,
    pub name: *const c_char,
    pub type_name: *const c_char,
    pub has_default: bool,
    pub statically_used: bool,
    pub statically_used_by: *const *const c_char,
    pub statically_used_by_count: usize,
}

#[repr(C)]
#[derive(Clone, Copy)]
pub struct NagaMessageView {
    pub r#type: *const c_char,
    pub message: *const c_char,
    pub line_num: u32,
    pub line_pos: u32,
    pub offset: u32,
    pub length: u32,
}

#[repr(C)]
#[derive(Clone, Copy)]
pub struct NagaConstantKv {
    pub key: *const c_char,
    pub value: f64,
}

struct BindingOwned {
    group: u32,
    binding: u32,
    name: Option<CString>,
    kind: Option<CString>,
    format: Option<CString>,
    access: Option<CString>,
    min_binding_size: u64,
}

struct EntryPointOwned {
    name: CString,
    stage: CString,
    _statically_used: Vec<BindingOwned>,
    statically_used_views: Vec<NagaBindingView>,
    immediate_size: u32,
    immediate_slots: u64,
    uses_workgroup_index: bool,
    uses_global_invocation_index: bool,
    required_subgroup_size: u32,
    has_subgroup_size_attr: bool,
}

struct OverrideOwned {
    identifier: CString,
    name: CString,
    type_name: CString,
    has_default: bool,
    statically_used: bool,
    _statically_used_by: Vec<CString>,
    statically_used_by_ptrs: Vec<*const c_char>,
}

struct MessageOwned {
    r#type: CString,
    message: CString,
    line_num: u32,
    line_pos: u32,
    offset: u32,
    length: u32,
}

pub struct NagaCompileResult {
    spirv: Vec<u32>,
    entry_points: Vec<EntryPointOwned>,
    _comparison_samplers: Vec<BindingOwned>,
    comparison_sampler_views: Vec<NagaBindingView>,
    overrides: Vec<OverrideOwned>,
    messages: Vec<MessageOwned>,
}

unsafe extern "C" {
    fn malloc(size: usize) -> *mut c_void;
    fn free(ptr: *mut c_void);
}

fn make_cstring(value: impl Into<String>) -> CString {
    match CString::new(value.into()) {
        Ok(s) => s,
        Err(err) => {
            let bytes: Vec<u8> = err.into_vec().into_iter().filter(|b| *b != 0).collect();
            CString::new(bytes).unwrap_or_else(|_| CString::new("").unwrap())
        }
    }
}

fn make_optional_cstring(value: Option<String>) -> Option<CString> {
    value.and_then(|s| {
        if s.is_empty() {
            None
        } else {
            Some(make_cstring(s))
        }
    })
}

fn set_spirv_to_hlsl_error(message: impl Into<String>) {
    LAST_SPIRV_TO_HLSL_ERROR.with(|last| {
        if let Ok(mut slot) = last.try_borrow_mut() {
            *slot = make_cstring(message.into());
        }
    });
}

fn ffi_catch<T>(fallback: impl FnOnce() -> T, body: impl FnOnce() -> T) -> T {
    std::panic::catch_unwind(std::panic::AssertUnwindSafe(body)).unwrap_or_else(|_| fallback())
}

fn opt_ptr(value: &Option<CString>) -> *const c_char {
    value.as_ref().map_or(ptr::null(), |s| s.as_ptr())
}

impl BindingOwned {
    fn from_binding(binding: BindingRef) -> Self {
        Self {
            group: binding.group,
            binding: binding.binding,
            name: make_optional_cstring(binding.name),
            kind: make_optional_cstring(binding.kind),
            format: make_optional_cstring(binding.format),
            access: make_optional_cstring(binding.access),
            min_binding_size: binding.min_binding_size,
        }
    }

    fn view(&self) -> NagaBindingView {
        NagaBindingView {
            group: self.group,
            binding: self.binding,
            name: opt_ptr(&self.name),
            kind: opt_ptr(&self.kind),
            format: opt_ptr(&self.format),
            access: opt_ptr(&self.access),
            min_binding_size: self.min_binding_size,
        }
    }
}

impl EntryPointOwned {
    fn from_entry_point(entry_point: EntryPointMeta) -> Self {
        let statically_used: Vec<BindingOwned> = entry_point
            .statically_used
            .into_iter()
            .map(BindingOwned::from_binding)
            .collect();
        let statically_used_views = statically_used.iter().map(BindingOwned::view).collect();
        Self {
            name: make_cstring(entry_point.name),
            stage: make_cstring(entry_point.stage),
            _statically_used: statically_used,
            statically_used_views,
            immediate_size: entry_point.immediate_size,
            immediate_slots: entry_point.immediate_slots,
            uses_workgroup_index: entry_point.uses_workgroup_index,
            uses_global_invocation_index: entry_point.uses_global_invocation_index,
            required_subgroup_size: entry_point.required_subgroup_size,
            has_subgroup_size_attr: entry_point.has_subgroup_size_attr,
        }
    }

    fn view(&self) -> NagaEntryPointView {
        NagaEntryPointView {
            name: self.name.as_ptr(),
            stage: self.stage.as_ptr(),
            statically_used: if self.statically_used_views.is_empty() {
                ptr::null()
            } else {
                self.statically_used_views.as_ptr()
            },
            statically_used_count: self.statically_used_views.len(),
            immediate_size: self.immediate_size,
            immediate_slots: self.immediate_slots,
            uses_workgroup_index: self.uses_workgroup_index,
            uses_global_invocation_index: self.uses_global_invocation_index,
            required_subgroup_size: self.required_subgroup_size,
            has_subgroup_size_attr: self.has_subgroup_size_attr,
        }
    }
}

impl OverrideOwned {
    fn from_override(override_info: OverrideInfo) -> Self {
        let statically_used_by: Vec<CString> = override_info
            .statically_used_by
            .into_iter()
            .map(make_cstring)
            .collect();
        let statically_used_by_ptrs = statically_used_by.iter().map(|s| s.as_ptr()).collect();
        Self {
            identifier: make_cstring(override_info.identifier),
            name: make_cstring(override_info.name),
            type_name: make_cstring(override_info.r#type),
            has_default: override_info.has_default,
            statically_used: override_info.statically_used,
            _statically_used_by: statically_used_by,
            statically_used_by_ptrs,
        }
    }

    fn view(&self) -> NagaOverrideView {
        NagaOverrideView {
            identifier: self.identifier.as_ptr(),
            name: self.name.as_ptr(),
            type_name: self.type_name.as_ptr(),
            has_default: self.has_default,
            statically_used: self.statically_used,
            statically_used_by: if self.statically_used_by_ptrs.is_empty() {
                ptr::null()
            } else {
                self.statically_used_by_ptrs.as_ptr()
            },
            statically_used_by_count: self.statically_used_by_ptrs.len(),
        }
    }
}

impl MessageOwned {
    fn from_message(message: WgslMessage) -> Self {
        Self {
            r#type: make_cstring(message.r#type),
            message: make_cstring(message.message),
            line_num: message.line_num,
            line_pos: message.line_pos,
            offset: message.offset,
            length: message.length,
        }
    }

    fn view(&self) -> NagaMessageView {
        NagaMessageView {
            r#type: self.r#type.as_ptr(),
            message: self.message.as_ptr(),
            line_num: self.line_num,
            line_pos: self.line_pos,
            offset: self.offset,
            length: self.length,
        }
    }
}

impl NagaCompileResult {
    fn from_compile_result(result: WgslCompileResult) -> Self {
        let comparison_samplers: Vec<BindingOwned> = result
            .comparison_samplers
            .into_iter()
            .map(BindingOwned::from_binding)
            .collect();
        let comparison_sampler_views = comparison_samplers.iter().map(BindingOwned::view).collect();
        Self {
            spirv: result.spirv.unwrap_or_default(),
            entry_points: result
                .entry_points
                .into_iter()
                .map(EntryPointOwned::from_entry_point)
                .collect(),
            _comparison_samplers: comparison_samplers,
            comparison_sampler_views,
            overrides: result
                .overrides
                .into_iter()
                .map(OverrideOwned::from_override)
                .collect(),
            messages: result
                .messages
                .into_iter()
                .map(MessageOwned::from_message)
                .collect(),
        }
    }

    fn from_messages(messages: Vec<WgslMessage>) -> Self {
        Self {
            spirv: Vec::new(),
            entry_points: Vec::new(),
            _comparison_samplers: Vec::new(),
            comparison_sampler_views: Vec::new(),
            overrides: Vec::new(),
            messages: messages
                .into_iter()
                .map(MessageOwned::from_message)
                .collect(),
        }
    }

    fn from_error(message: &str) -> Self {
        Self::from_messages(vec![WgslMessage {
            r#type: "error".to_string(),
            message: message.to_string(),
            line_num: 0,
            line_pos: 0,
            offset: 0,
            length: 0,
        }])
    }
}

unsafe fn source_from_raw<'a>(
    source: *const c_char,
    source_len: usize,
) -> Result<&'a str, NagaCompileResult> {
    if source.is_null() {
        if source_len == 0 {
            return Ok("");
        }
        return Err(NagaCompileResult::from_error("WGSL source pointer is null"));
    }
    // nosec
    let bytes = unsafe { slice::from_raw_parts(source.cast::<u8>(), source_len) };
    std::str::from_utf8(bytes)
        .map_err(|_| NagaCompileResult::from_error("WGSL source is not valid UTF-8"))
}

unsafe fn cstr_to_string(ptr: *const c_char) -> Option<String> {
    if ptr.is_null() {
        return None;
    }
    Some(CStr::from_ptr(ptr).to_string_lossy().into_owned())
}

#[no_mangle]
pub extern "C" fn naga_install_panic_suppression() {
    ffi_catch(|| (), install_panic_suppression);
}

#[no_mangle]
/// # Safety
/// `source` must reference `source_len` readable bytes when non-null.
pub unsafe extern "C" fn naga_compile_wgsl(
    source: *const c_char,
    source_len: usize,
) -> *mut NagaCompileResult {
    ffi_catch(
        || {
            Box::into_raw(Box::new(NagaCompileResult::from_error(
                "internal WgslBridge panic during WGSL compilation",
            )))
        },
        || {
            install_panic_suppression();
            // nosec
            let source = match unsafe { source_from_raw(source, source_len) } {
                Ok(source) => source,
                Err(result) => return Box::into_raw(Box::new(result)),
            };
            let result = match compile_with_meta(source) {
                Ok(result) => NagaCompileResult::from_compile_result(result),
                Err(messages) => NagaCompileResult::from_messages(messages),
            };
            Box::into_raw(Box::new(result))
        },
    )
}

#[no_mangle]
/// # Safety
/// `result` must be null or an allocation returned by `naga_compile_wgsl` that has not been freed.
pub unsafe extern "C" fn naga_result_free(result: *mut NagaCompileResult) {
    ffi_catch(
        || (),
        || {
            if !result.is_null() {
                unsafe {
                    // nosec
                    drop(Box::from_raw(result));
                }
            }
        },
    );
}

#[no_mangle]
/// # Safety
/// `result` and `out_word_count`, when non-null, must point to valid objects for the duration of the call.
pub unsafe extern "C" fn naga_result_spirv(
    result: *const NagaCompileResult,
    out_word_count: *mut usize,
) -> *const u32 {
    ffi_catch(ptr::null, || {
        if !out_word_count.is_null() {
            unsafe {
                *out_word_count = 0;
            }
        }
        let result = unsafe { result.as_ref() };
        let Some(result) = result else {
            return ptr::null();
        };
        if result.spirv.is_empty() {
            return ptr::null();
        }
        if !out_word_count.is_null() {
            unsafe {
                // nosec
                *out_word_count = result.spirv.len();
            }
        }
        result.spirv.as_ptr()
    })
}

#[no_mangle]
/// # Safety
/// `result` must be null or point to a live result returned by `naga_compile_wgsl`.
pub unsafe extern "C" fn naga_result_entry_point_count(result: *const NagaCompileResult) -> usize {
    ffi_catch(
        || 0,
        || unsafe { result.as_ref() }.map_or(0, |r| r.entry_points.len()),
    )
}

#[no_mangle]
/// # Safety
/// `result` must be null or live, and `out` must be null or writable for one view.
pub unsafe extern "C" fn naga_result_entry_point(
    result: *const NagaCompileResult,
    i: usize,
    out: *mut NagaEntryPointView,
) {
    ffi_catch(
        || (),
        || {
            if out.is_null() {
                return;
            }
            let view = unsafe { result.as_ref() }
                .and_then(|r| r.entry_points.get(i))
                .map(EntryPointOwned::view)
                .unwrap_or(NagaEntryPointView {
                    name: ptr::null(),
                    stage: ptr::null(),
                    statically_used: ptr::null(),
                    statically_used_count: 0,
                    immediate_size: 0,
                    immediate_slots: 0,
                    uses_workgroup_index: false,
                    uses_global_invocation_index: false,
                    required_subgroup_size: 0,
                    has_subgroup_size_attr: false,
                });
            unsafe {
                *out = view;
            }
        },
    );
}

#[no_mangle]
/// # Safety
/// `result` must be null or point to a live result returned by `naga_compile_wgsl`.
pub unsafe extern "C" fn naga_result_comparison_sampler_count(
    result: *const NagaCompileResult,
) -> usize {
    ffi_catch(
        || 0,
        || unsafe { result.as_ref() }.map_or(0, |r| r.comparison_sampler_views.len()),
    )
}

#[no_mangle]
/// # Safety
/// `result` must be null or live, and `out` must be null or writable for one view.
pub unsafe extern "C" fn naga_result_comparison_sampler(
    result: *const NagaCompileResult,
    i: usize,
    out: *mut NagaBindingView,
) {
    ffi_catch(
        || (),
        || {
            if out.is_null() {
                return;
            }
            let view = unsafe { result.as_ref() }
                .and_then(|r| r.comparison_sampler_views.get(i))
                .copied()
                .unwrap_or(NagaBindingView {
                    group: 0,
                    binding: 0,
                    name: ptr::null(),
                    kind: ptr::null(),
                    format: ptr::null(),
                    access: ptr::null(),
                    min_binding_size: 0,
                });
            unsafe {
                *out = view;
            }
        },
    );
}

#[no_mangle]
/// # Safety
/// `result` must be null or point to a live result returned by `naga_compile_wgsl`.
pub unsafe extern "C" fn naga_result_override_count(result: *const NagaCompileResult) -> usize {
    ffi_catch(
        || 0,
        || unsafe { result.as_ref() }.map_or(0, |r| r.overrides.len()),
    )
}

#[no_mangle]
/// # Safety
/// `result` must be null or live, and `out` must be null or writable for one view.
pub unsafe extern "C" fn naga_result_override(
    result: *const NagaCompileResult,
    i: usize,
    out: *mut NagaOverrideView,
) {
    ffi_catch(
        || (),
        || {
            if out.is_null() {
                return;
            }
            let view = unsafe { result.as_ref() }
                .and_then(|r| r.overrides.get(i))
                .map(OverrideOwned::view)
                .unwrap_or(NagaOverrideView {
                    identifier: ptr::null(),
                    name: ptr::null(),
                    type_name: ptr::null(),
                    has_default: false,
                    statically_used: false,
                    statically_used_by: ptr::null(),
                    statically_used_by_count: 0,
                });
            unsafe {
                *out = view;
            }
        },
    );
}

#[no_mangle]
/// # Safety
/// `result` must be null or point to a live result returned by `naga_compile_wgsl`.
pub unsafe extern "C" fn naga_result_message_count(result: *const NagaCompileResult) -> usize {
    ffi_catch(
        || 0,
        || unsafe { result.as_ref() }.map_or(0, |r| r.messages.len()),
    )
}

#[no_mangle]
/// # Safety
/// `result` must be null or live, and `out` must be null or writable for one view.
pub unsafe extern "C" fn naga_result_message(
    result: *const NagaCompileResult,
    i: usize,
    out: *mut NagaMessageView,
) {
    ffi_catch(
        || (),
        || {
            if out.is_null() {
                return;
            }
            let view = unsafe { result.as_ref() }
                .and_then(|r| r.messages.get(i))
                .map(MessageOwned::view)
                .unwrap_or(NagaMessageView {
                    r#type: ptr::null(),
                    message: ptr::null(),
                    line_num: 0,
                    line_pos: 0,
                    offset: 0,
                    length: 0,
                });
            unsafe {
                *out = view;
            }
        },
    );
}

#[no_mangle]
/// # Safety
/// Pointer/count pairs must reference readable data, C strings must be terminated, and outputs must be writable.
pub unsafe extern "C" fn naga_bake_with_constants_ex(
    source: *const c_char,
    source_len: usize,
    kvs: *const NagaConstantKv,
    kv_count: usize,
    entry_point: *const c_char,
    out_word_count: *mut usize,
    out_required_subgroup_size: *mut u32,
) -> *const u32 {
    ffi_catch(ptr::null, || {
        install_panic_suppression();
        if !out_word_count.is_null() {
            unsafe {
                // nosec
                *out_word_count = 0;
            }
        }
        if !out_required_subgroup_size.is_null() {
            unsafe {
                // nosec
                *out_required_subgroup_size = 0;
            }
        }
        // nosec
        let source = match unsafe { source_from_raw(source, source_len) } {
            Ok(source) => source,
            Err(_) => return ptr::null(),
        };
        let constants_slice = if kvs.is_null() || kv_count == 0 {
            &[]
        } else {
            // nosec
            unsafe { slice::from_raw_parts(kvs, kv_count) }
        };
        let mut constants = HashMap::new();
        for kv in constants_slice {
            let Some(key) = (unsafe { cstr_to_string(kv.key) }) else {
                continue;
            };
            constants.insert(key, kv.value);
        }
        let entry_point = unsafe { cstr_to_string(entry_point) };
        let Some(baked) = bake_wgsl_with_constants_ex(source, constants, entry_point.as_deref())
        else {
            return ptr::null();
        };
        if baked.spirv.is_empty() {
            return ptr::null();
        }

        let byte_count = baked.spirv.len() * std::mem::size_of::<u32>();
        let dst = unsafe { malloc(byte_count).cast::<u32>() };
        if dst.is_null() {
            return ptr::null();
        }
        unsafe {
            ptr::copy_nonoverlapping(baked.spirv.as_ptr(), dst, baked.spirv.len());
            if !out_word_count.is_null() {
                *out_word_count = baked.spirv.len();
            }
            if !out_required_subgroup_size.is_null() {
                *out_required_subgroup_size = baked.required_subgroup_size;
            }
        }
        dst
    })
}

#[no_mangle]
/// # Safety
/// Pointer/count pairs must reference readable data, C strings must be terminated, and outputs must be writable.
pub unsafe extern "C" fn naga_bake_with_constants(
    source: *const c_char,
    source_len: usize,
    kvs: *const NagaConstantKv,
    kv_count: usize,
    entry_point: *const c_char,
    out_word_count: *mut usize,
) -> *const u32 {
    ffi_catch(ptr::null, || unsafe {
        naga_bake_with_constants_ex(
            source,
            source_len,
            kvs,
            kv_count,
            entry_point,
            out_word_count,
            ptr::null_mut(),
        )
    })
}

#[no_mangle]
/// # Safety
/// `spirv` must be null or an allocation returned by `naga_bake_with_constants` that has not been freed.
pub unsafe extern "C" fn naga_bake_free(spirv: *const u32) {
    ffi_catch(
        || (),
        || {
            if !spirv.is_null() {
                unsafe {
                    free(spirv.cast_mut().cast::<c_void>());
                }
            }
        },
    );
}

#[no_mangle]
/// # Safety
/// Pointer/count pairs must reference readable data, C strings must be terminated, and `out_len` must be writable.
pub unsafe extern "C" fn naga_spirv_to_hlsl_ex(
    words: *const u32,
    word_count: usize,
    entry_point: *const c_char,
    stage: *const c_char,
    required_subgroup_size: u32,
    snorm10_vertex_loc_mask: u32,
    out_len: *mut usize,
) -> *const c_char {
    ffi_catch(
        || {
            set_spirv_to_hlsl_error("internal WgslBridge panic during SPIR-V to HLSL conversion");
            ptr::null()
        },
        || {
            install_panic_suppression();
            if !out_len.is_null() {
                unsafe {
                    // nosec
                    *out_len = 0;
                }
            }
            if words.is_null() || word_count == 0 {
                return ptr::null();
            }

            // nosec
            let words_slice = unsafe { slice::from_raw_parts(words, word_count) };
            // nosec
            let entry_point = unsafe { cstr_to_string(entry_point) };
            // nosec
            let stage = unsafe { cstr_to_string(stage) };
            let hlsl = match spirv_to_hlsl_with_options(
                words_slice,
                entry_point.as_deref(),
                stage.as_deref(),
                required_subgroup_size,
                snorm10_vertex_loc_mask,
            ) {
                Ok(hlsl) => {
                    set_spirv_to_hlsl_error("");
                    hlsl
                }
                Err(err) => {
                    set_spirv_to_hlsl_error(err);
                    return ptr::null();
                }
            };

            let bytes = hlsl.as_bytes();
            let dst = unsafe { malloc(bytes.len() + 1).cast::<c_char>() };
            if dst.is_null() {
                return ptr::null();
            }
            unsafe {
                ptr::copy_nonoverlapping(bytes.as_ptr(), dst.cast::<u8>(), bytes.len());
                *dst.add(bytes.len()) = 0;
                if !out_len.is_null() {
                    *out_len = bytes.len();
                }
            }
            dst
        },
    )
}

#[no_mangle]
/// # Safety
/// Pointer/count pairs must reference readable data, C strings must be terminated, and `out_len` must be writable.
pub unsafe extern "C" fn naga_spirv_to_hlsl(
    words: *const u32,
    word_count: usize,
    entry_point: *const c_char,
    stage: *const c_char,
    out_len: *mut usize,
) -> *const c_char {
    ffi_catch(ptr::null, || unsafe {
        naga_spirv_to_hlsl_ex(words, word_count, entry_point, stage, 0, 0, out_len)
    })
}

#[no_mangle]
pub extern "C" fn naga_spirv_to_hlsl_error() -> *const c_char {
    ffi_catch(ptr::null, || {
        LAST_SPIRV_TO_HLSL_ERROR
            .with(|last| last.try_borrow().map_or(ptr::null(), |slot| slot.as_ptr()))
    })
}

#[no_mangle]
/// # Safety
/// `text` must be null or an allocation returned by this bridge that has not been freed.
pub unsafe extern "C" fn naga_string_free(text: *const c_char) {
    ffi_catch(
        || (),
        || {
            if !text.is_null() {
                unsafe {
                    free(text.cast_mut().cast::<c_void>());
                }
            }
        },
    );
}
