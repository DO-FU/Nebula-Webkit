use adblock::lists::{FilterSet, ParseOptions};
use adblock::request::Request;
use adblock::Engine;
use std::cell::RefCell;
use std::ffi::CStr;
use std::os::raw::{c_char, c_int};
use std::sync::atomic::{AtomicU64, Ordering};
use std::sync::RwLock;

static LIST_VER: AtomicU64 = AtomicU64::new(0);
static RAW_LIST: RwLock<Option<String>> = RwLock::new(None);

thread_local! {
    static LOCAL_ENGINE: RefCell<(u64, Option<Engine>)> = const { RefCell::new((0, None)) };
}

#[no_mangle]
pub extern "C" fn nebula_adblock_load_file(path_utf8: *const c_char) -> c_int {
    if path_utf8.is_null() {
        return -1;
    }
    let path_str = match unsafe { CStr::from_ptr(path_utf8) }.to_str() {
        Ok(s) => s,
        Err(_) => return -2,
    };
    let content = match std::fs::read_to_string(path_str) {
        Ok(c) => c,
        Err(_) => return -3,
    };
    match RAW_LIST.write() {
        Ok(mut guard) => {
            *guard = Some(content);
            LIST_VER.fetch_add(1, Ordering::Release);
            0
        }
        Err(_) => -4,
    }
}

#[no_mangle]
pub extern "C" fn nebula_adblock_should_block(
    url_utf8: *const c_char,
    source_url_utf8: *const c_char,
    request_type_utf8: *const c_char,
) -> c_int {
    if url_utf8.is_null() {
        return 0;
    }
    let url = match unsafe { CStr::from_ptr(url_utf8) }.to_str() {
        Ok(s) => s,
        Err(_) => return 0,
    };
    let source = if source_url_utf8.is_null() {
        url
    } else {
        unsafe { CStr::from_ptr(source_url_utf8) }.to_str().unwrap_or(url)
    };
    let rtype = if request_type_utf8.is_null() {
        "other"
    } else {
        unsafe { CStr::from_ptr(request_type_utf8) }.to_str().unwrap_or("other")
    };

    let cur_ver = LIST_VER.load(Ordering::Acquire);
    if cur_ver == 0 {
        return 0;
    }

    LOCAL_ENGINE.with(|cell| {
        let mut slot = cell.borrow_mut();
        if slot.0 != cur_ver {
            let text_opt = RAW_LIST.read().ok().and_then(|g| g.clone());
            slot.1 = text_opt.map(|txt| {
                let mut fs = FilterSet::new(false);
                fs.add_filter_list(txt, ParseOptions::default());
                Engine::new_with_filter_set(fs)
            });
            slot.0 = cur_ver;
        }
        let engine = match slot.1.as_ref() {
            Some(e) => e,
            None => return 0,
        };
        match Request::new(url, source, rtype, "") {
            Ok(req) => {
                let res = engine.check_network_request(&req);
                if res.filter.is_some() && res.exception.is_none() {
                    1
                } else {
                    0
                }
            }
            Err(_) => 0,
        }
    })
}

#[no_mangle]
pub extern "C" fn nebula_adblock_clear() {
    if let Ok(mut guard) = RAW_LIST.write() {
        *guard = None;
        LIST_VER.fetch_add(1, Ordering::Release);
    }
}
