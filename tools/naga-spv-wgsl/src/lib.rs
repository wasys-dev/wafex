// SPDX-License-Identifier: MIT
use core::slice;

#[no_mangle]
pub extern "C" fn alloc(len: usize) -> *mut u8 {
    if len == 0 {
        return core::ptr::null_mut();
    }
    let boxed: Box<[u8]> = vec![0u8; len].into_boxed_slice();
    Box::into_raw(boxed) as *mut u8
}

#[no_mangle]
pub extern "C" fn dealloc(ptr: *mut u8, len: usize) {
    if ptr.is_null() || len == 0 {
        return;
    }
    unsafe {
        let s = slice::from_raw_parts_mut(ptr, len);
        drop(Box::from_raw(s));
    }
}

fn write_output(text: String, out_ptr_ptr: *mut u32, out_len_ptr: *mut u32) {
    let boxed: Box<[u8]> = text.into_bytes().into_boxed_slice();
    let len = boxed.len() as u32;
    let ptr = Box::into_raw(boxed) as *mut u8 as u32;
    unsafe {
        if !out_ptr_ptr.is_null() {
            *out_ptr_ptr = ptr;
        }
        if !out_len_ptr.is_null() {
            *out_len_ptr = len;
        }
    }
}

fn translate(spv: &[u8]) -> Result<String, String> {
    let opts = naga::front::spv::Options::default();
    let module = naga::front::spv::parse_u8_slice(spv, &opts)
        .map_err(|e| format!("naga spv parse error: {e:?}"))?;
    let mut validator = naga::valid::Validator::new(
        naga::valid::ValidationFlags::all(),
        naga::valid::Capabilities::all(),
    );
    let info = validator
        .validate(&module)
        .map_err(|e| format!("naga validation error: {e:?}"))?;
    naga::back::wgsl::write_string(&module, &info, naga::back::wgsl::WriterFlags::empty())
        .map_err(|e| format!("naga wgsl write error: {e:?}"))
}

#[no_mangle]
pub extern "C" fn spv_to_wgsl(
    spv_ptr: *const u8,
    spv_len: usize,
    out_ptr_ptr: *mut u32,
    out_len_ptr: *mut u32,
) -> i32 {
    if spv_ptr.is_null() || spv_len == 0 {
        write_output("empty SPIR-V input".to_string(), out_ptr_ptr, out_len_ptr);
        return 1;
    }
    let spv = unsafe { slice::from_raw_parts(spv_ptr, spv_len) };
    match translate(spv) {
        Ok(wgsl) => {
            write_output(wgsl, out_ptr_ptr, out_len_ptr);
            0
        }
        Err(err) => {
            write_output(err, out_ptr_ptr, out_len_ptr);
            1
        }
    }
}
