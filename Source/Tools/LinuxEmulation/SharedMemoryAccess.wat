;; SPDX-License-Identifier: MIT

(module
  (import "env" "memory" (memory $primary i64 1 262144 shared))
  (import "fex_shared_memory" "bytes" (memory $shared i64 1 262144 shared))

  ;; The caller owns bounds, generation, and permission checks for these trusted
  ;; private ABI operations. Atomic addresses must also be naturally aligned.
  (func (export "fex_shared_read")
    (param $dst i64) (param $src i64) (param $len i64)
    local.get $dst
    local.get $src
    local.get $len
    memory.copy 0 1
  )

  (func (export "fex_shared_write")
    (param $dst i64) (param $src i64) (param $len i64)
    local.get $dst
    local.get $src
    local.get $len
    memory.copy 1 0
  )

  (func (export "fex_shared_load_u64") (param $address i64) (result i64)
    local.get $address
    i64.atomic.load 1
  )

  (func (export "fex_shared_cmpxchg_u64")
    (param $address i64) (param $expected i64) (param $replacement i64)
    (result i64)
    local.get $address
    local.get $expected
    local.get $replacement
    i64.atomic.rmw.cmpxchg 1
  )

  (func (export "fex_shared_atomic_load")
    (param $address i64) (param $width i32) (result i64)
    local.get $width
    i32.const 1
    i32.eq
    if
      local.get $address
      i64.atomic.load8_u 1
      return
    end
    local.get $width
    i32.const 2
    i32.eq
    if
      local.get $address
      i64.atomic.load16_u 1
      return
    end
    local.get $width
    i32.const 4
    i32.eq
    if
      local.get $address
      i64.atomic.load32_u 1
      return
    end
    local.get $width
    i32.const 8
    i32.eq
    if
      local.get $address
      i64.atomic.load 1
      return
    end
    unreachable
  )

  (func (export "fex_shared_atomic_cmpxchg")
    (param $address i64) (param $width i32) (param $expected i64) (param $replacement i64)
    (result i64)
    local.get $width
    i32.const 1
    i32.eq
    if
      local.get $address
      local.get $expected
      local.get $replacement
      i64.atomic.rmw8.cmpxchg_u 1
      return
    end
    local.get $width
    i32.const 2
    i32.eq
    if
      local.get $address
      local.get $expected
      local.get $replacement
      i64.atomic.rmw16.cmpxchg_u 1
      return
    end
    local.get $width
    i32.const 4
    i32.eq
    if
      local.get $address
      local.get $expected
      local.get $replacement
      i64.atomic.rmw32.cmpxchg_u 1
      return
    end
    local.get $width
    i32.const 8
    i32.eq
    if
      local.get $address
      local.get $expected
      local.get $replacement
      i64.atomic.rmw.cmpxchg 1
      return
    end
    unreachable
  )

  (func (export "fex_shared_capacity") (result i64)
    memory.size 1
    i64.const 65536
    i64.mul
  )
)
