#![allow(unsafe_code)]

//! Minimal safe wrapper directly over `rquickjs-sys` (QuickJS C API).
//!
//! Drops `rquickjs`, `rquickjs-core`, `hashbrown`, `allocator-api2`, `equivalent`, and
//! `foldhash`, initializes only the JS intrinsics needed by `yt-dlp/ejs`, and exposes
//! `JS_WriteObject` / `JS_ReadObject` so the EJS solver bundle can be cached as bytecode.

use std::ffi::CString;
use std::ptr;
use std::slice;

use rquickjs_sys as qjs;

pub(crate) struct QjsRuntime {
    rt: *mut qjs::JSRuntime,
    ctx: *mut qjs::JSContext,
}

impl Drop for QjsRuntime {
    fn drop(&mut self) {
        unsafe {
            if !self.ctx.is_null() {
                qjs::JS_FreeContext(self.ctx);
                self.ctx = ptr::null_mut();
            }
            if !self.rt.is_null() {
                qjs::JS_FreeRuntime(self.rt);
                self.rt = ptr::null_mut();
            }
        }
    }
}

impl QjsRuntime {
    pub(crate) fn new(max_stack: usize, memory_limit: usize) -> Result<Self, String> {
        unsafe {
            let rt = qjs::JS_NewRuntime();
            if rt.is_null() {
                return Err("JS_NewRuntime returned null".into());
            }
            qjs::JS_SetMaxStackSize(rt, max_stack as qjs::size_t);
            qjs::JS_SetMemoryLimit(rt, memory_limit as qjs::size_t);

            let ctx = qjs::JS_NewContext(rt);
            if ctx.is_null() {
                qjs::JS_FreeRuntime(rt);
                return Err("JS_NewContext returned null".into());
            }

            Ok(Self { rt, ctx })
        }
    }

    pub(crate) fn run_gc(&self) {
        unsafe { qjs::JS_RunGC(self.rt) };
    }

    fn is_exception(val: qjs::JSValue) -> bool {
        val.tag == i64::from(qjs::JS_TAG_EXCEPTION)
    }

    fn value_to_string(&self, val: qjs::JSValue) -> Result<String, String> {
        unsafe {
            let mut len: qjs::size_t = 0;
            let ptr = qjs::JS_ToCStringLen2(self.ctx, &raw mut len, val, false);
            if ptr.is_null() {
                return Err("JS_ToCStringLen2 returned null".into());
            }
            let bytes = slice::from_raw_parts(ptr.cast::<u8>(), len as usize);
            let s = String::from_utf8_lossy(bytes).into_owned();
            qjs::JS_FreeCString(self.ctx, ptr);
            Ok(s)
        }
    }

    fn take_exception(&self) -> String {
        unsafe {
            let exc = qjs::JS_GetException(self.ctx);
            let msg = self
                .value_to_string(exc)
                .unwrap_or_else(|_| "unknown JS exception".into());
            qjs::JS_FreeValue(self.ctx, exc);
            msg
        }
    }

    /// Compile a global script to stripped QuickJS bytecode without executing it.
    pub(crate) fn compile_to_bytecode(&self, name: &str, src: &str) -> Result<Vec<u8>, String> {
        let c_src = CString::new(src).map_err(|_| "script contains NUL byte".to_string())?;
        let c_name = CString::new(name).map_err(|_| "script name contains NUL byte".to_string())?;
        let eval_flags = (qjs::JS_EVAL_TYPE_GLOBAL | qjs::JS_EVAL_FLAG_COMPILE_ONLY).cast_signed();
        let write_flags = (qjs::JS_WRITE_OBJ_BYTECODE
            | qjs::JS_WRITE_OBJ_STRIP_SOURCE
            | qjs::JS_WRITE_OBJ_STRIP_DEBUG)
            .cast_signed();

        unsafe {
            let obj = qjs::JS_Eval(
                self.ctx,
                c_src.as_ptr(),
                src.len() as qjs::size_t,
                c_name.as_ptr(),
                eval_flags,
            );
            if Self::is_exception(obj) {
                return Err(self.take_exception());
            }

            let mut out_len: qjs::size_t = 0;
            let buf = qjs::JS_WriteObject(self.ctx, &raw mut out_len, obj, write_flags);
            qjs::JS_FreeValue(self.ctx, obj);
            if buf.is_null() {
                return Err(self.take_exception());
            }
            let bytes = slice::from_raw_parts(buf, out_len as usize).to_vec();
            qjs::js_free(self.ctx, buf.cast());
            Ok(bytes)
        }
    }

    /// Deserialize and execute a QuickJS bytecode blob produced by `compile_to_bytecode`.
    pub(crate) fn eval_bytecode(&self, bytecode: &[u8]) -> Result<(), String> {
        let read_flags = qjs::JS_READ_OBJ_BYTECODE.cast_signed();
        unsafe {
            let obj = qjs::JS_ReadObject(
                self.ctx,
                bytecode.as_ptr(),
                bytecode.len() as qjs::size_t,
                read_flags,
            );
            if Self::is_exception(obj) {
                return Err(self.take_exception());
            }
            let res = qjs::JS_EvalFunction(self.ctx, obj);
            if Self::is_exception(res) {
                return Err(self.take_exception());
            }
            qjs::JS_FreeValue(self.ctx, res);
            Ok(())
        }
    }

    /// Call a global JS function `func_name(arg)` and return its string result.
    pub(crate) fn call_global_str(&self, func_name: &str, arg: &str) -> Result<String, String> {
        let c_name =
            CString::new(func_name).map_err(|_| "function name contains NUL byte".to_string())?;
        unsafe {
            let global = qjs::JS_GetGlobalObject(self.ctx);
            let func = qjs::JS_GetPropertyStr(self.ctx, global, c_name.as_ptr());
            if Self::is_exception(func) {
                qjs::JS_FreeValue(self.ctx, global);
                return Err(self.take_exception());
            }

            let js_arg =
                qjs::JS_NewStringLen(self.ctx, arg.as_ptr().cast(), arg.len() as qjs::size_t);
            if Self::is_exception(js_arg) {
                qjs::JS_FreeValue(self.ctx, func);
                qjs::JS_FreeValue(self.ctx, global);
                return Err(self.take_exception());
            }

            let mut argv = [js_arg];
            let res = qjs::JS_Call(self.ctx, func, global, 1, argv.as_mut_ptr());
            qjs::JS_FreeValue(self.ctx, js_arg);
            qjs::JS_FreeValue(self.ctx, func);
            qjs::JS_FreeValue(self.ctx, global);

            if Self::is_exception(res) {
                return Err(self.take_exception());
            }
            let out = self.value_to_string(res);
            qjs::JS_FreeValue(self.ctx, res);
            out
        }
    }
}
