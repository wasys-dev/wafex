// SPDX-License-Identifier: MIT
use core::slice;

#[no_mangle]
pub extern "C" fn alloc(len: usize) -> *mut u8 {
    if len == 0 || len > isize::MAX as usize {
        return core::ptr::null_mut();
    }
    let boxed: Box<[u8]> = vec![0u8; len].into_boxed_slice();
    Box::into_raw(boxed) as *mut u8
}

#[no_mangle]
pub extern "C" fn dealloc(ptr: *mut u8, len: usize) {
    if ptr.is_null() || len == 0 || len > isize::MAX as usize {
        return;
    }
    unsafe {
        let s = slice::from_raw_parts_mut(ptr, len);
        drop(Box::from_raw(s));
    }
}

fn write_output(text: String, out_ptr_ptr: *mut u32, out_len_ptr: *mut u32) {
    if out_ptr_ptr.is_null() || out_len_ptr.is_null() {
        return;
    }
    let boxed: Box<[u8]> = text.into_bytes().into_boxed_slice();
    let Ok(len) = u32::try_from(boxed.len()) else {
        unsafe {
            *out_ptr_ptr = 0;
            *out_len_ptr = 0;
        }
        return;
    };
    let raw_ptr = Box::into_raw(boxed) as *mut u8;
    let Ok(ptr) = u32::try_from(raw_ptr as usize) else {
        unsafe {
            let s = slice::from_raw_parts_mut(raw_ptr, len as usize);
            drop(Box::from_raw(s));
            *out_ptr_ptr = 0;
            *out_len_ptr = 0;
        }
        return;
    };
    unsafe {
        *out_ptr_ptr = ptr;
        *out_len_ptr = len;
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
    if spv_len > isize::MAX as usize {
        write_output(
            "SPIR-V input exceeds maximum slice length".to_string(),
            out_ptr_ptr,
            out_len_ptr,
        );
        return 1;
    }
    if spv_len < 20 || spv_len % 4 != 0 {
        write_output(
            "invalid SPIR-V byte length: must be >= 20 and 4-byte aligned".to_string(),
            out_ptr_ptr,
            out_len_ptr,
        );
        return 1;
    }
    let spv = unsafe { slice::from_raw_parts(spv_ptr, spv_len) };
    let res = std::panic::catch_unwind(std::panic::AssertUnwindSafe(|| translate(spv)));
    match res {
        Ok(Ok(wgsl)) => {
            write_output(wgsl, out_ptr_ptr, out_len_ptr);
            0
        }
        Ok(Err(err)) => {
            write_output(err, out_ptr_ptr, out_len_ptr);
            1
        }
        Err(_) => {
            write_output("naga translation panicked".to_string(), out_ptr_ptr, out_len_ptr);
            1
        }
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn alloc_and_dealloc_handle_bounds() {
        assert!(alloc(0).is_null());
        assert!(alloc(isize::MAX as usize + 1).is_null());
        dealloc(core::ptr::null_mut(), 16);
        let p = alloc(16);
        assert!(!p.is_null());
        dealloc(p, 16);
    }

    #[test]
    fn spv_to_wgsl_rejects_invalid_lengths_and_null_outputs() {
        assert_eq!(
            spv_to_wgsl(core::ptr::null(), 0, core::ptr::null_mut(), core::ptr::null_mut()),
            1
        );
        let unaligned = [0u8; 5];
        assert_eq!(
            spv_to_wgsl(unaligned.as_ptr(), unaligned.len(), core::ptr::null_mut(), core::ptr::null_mut()),
            1
        );
        let too_short = [0u8; 16];
        assert_eq!(
            spv_to_wgsl(too_short.as_ptr(), too_short.len(), core::ptr::null_mut(), core::ptr::null_mut()),
            1
        );
    }
}
