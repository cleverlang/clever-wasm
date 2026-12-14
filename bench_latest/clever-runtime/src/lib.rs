//! Owned C workspace for this suite's single-argument i32 exports.
use std::fmt;

unsafe extern "C" {
    fn clever_wasm_load(
        bytes: *const u8,
        len: u64,
        vm: *mut u64,
        words: u64,
        mem: *mut u8,
        capacity: u64,
    ) -> u32;
    fn clever_wasm_find_export(
        bytes: *const u8,
        len: u64,
        vm: *const u64,
        words: u64,
        name: *const u8,
        name_len: u64,
    ) -> u32;
    fn clever_wasm_call(
        vm: *mut u64,
        words: u64,
        mem: *mut u8,
        capacity: u64,
        function: u32,
        args: *const u64,
        args_len: u64,
        argc: u32,
        fuel: u64,
        results: *mut u64,
        results_len: u64,
    ) -> u32;
}

#[derive(Debug)]
pub struct Status(pub &'static str, pub u32);

impl fmt::Display for Status {
    fn fmt(&self, f: &mut fmt::Formatter<'_>) -> fmt::Result {
        write!(f, "clever {} returned {}", self.0, self.1)
    }
}

impl std::error::Error for Status {}

pub struct Instance {
    vm: Vec<u64>,
    memory: Vec<u8>,
    function: u32,
}

impl Instance {
    pub fn new(bytes: &[u8], export: &str) -> Result<Self, Status> {
        let mut vm = vec![0; 131072];
        let mut memory = vec![0; 4 * 1024 * 1024];
        // Separate allocations satisfy the disjoint mutable-slice ABI.
        let status = unsafe {
            clever_wasm_load(
                bytes.as_ptr(),
                bytes.len() as u64,
                vm.as_mut_ptr(),
                vm.len() as u64,
                memory.as_mut_ptr(),
                memory.len() as u64,
            )
        };
        if status != 0 {
            return Err(Status("load", status));
        }
        let function = unsafe {
            clever_wasm_find_export(
                bytes.as_ptr(),
                bytes.len() as u64,
                vm.as_ptr(),
                vm.len() as u64,
                export.as_ptr(),
                export.len() as u64,
            )
        };
        if function == u32::MAX {
            return Err(Status("export", 20));
        }
        Ok(Self {
            vm,
            memory,
            function,
        })
    }

    pub fn call(&mut self, arg: i32) -> Result<i32, Status> {
        let arg = u64::from(arg as u32);
        let mut result = 0u64;
        // The exported functions in these suites take and return one i32.
        let status = unsafe {
            clever_wasm_call(
                self.vm.as_mut_ptr(),
                self.vm.len() as u64,
                self.memory.as_mut_ptr(),
                self.memory.len() as u64,
                self.function,
                &arg,
                1,
                1,
                5_000_000_000,
                &mut result,
                1,
            )
        };
        match status {
            0 => Ok(result as i32),
            code => Err(Status("call", code)),
        }
    }
}
