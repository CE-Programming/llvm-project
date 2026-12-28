; RUN: llc -O2 -mtriple=ez80-none-elf -z80-gas-style -verify-machineinstrs < %s | FileCheck %s
; Keep the small object addressable from IX across a call even if a large
; array appears first. Do not preallocate the array ahead of spill slots.
; CHECK-LABEL: _near_slot:
; CHECK: ld (ix - [[OFFSET:[0-9]+]]), hl
; CHECK: call _fill
; CHECK: ld hl, (ix - [[OFFSET]])
; CHECK: ret
declare void @fill(ptr)
define i24 @near_slot(i24 %value) {
entry:
  %buf = alloca [770 x i8], align 1
  %small = alloca i24, align 1
  store volatile i24 %value, ptr %small, align 1
  call void @fill(ptr %buf)
  %v = load volatile i24, ptr %small, align 1
  ret i24 %v
}

; A base shared by accesses to a single array can still be placed after
; spills. Reload that base from a near slot, then reuse it for both bytes.
; CHECK-LABEL: _reuse_base:
; CHECK: ld (ix - [[BASE:[0-9]+]]), iy
; CHECK: call _fill
; CHECK: ld iy, (ix - [[BASE]])
; CHECK-NEXT: ld a, (iy + 0)
; CHECK-NEXT: ld l, (iy + 1)
; CHECK-NEXT: ld (iy + 1), a
; CHECK-NEXT: ld (iy + 0), l
define i24 @reuse_base(i24 %seed) {
entry:
  %buf = alloca [384 x i8], align 1
  %second = getelementptr i8, ptr %buf, i24 1
  %a = add i24 %seed, 7
  %b = xor i24 %seed, 85
  call void @fill(ptr %buf)
  %x = load volatile i8, ptr %buf
  %y = load volatile i8, ptr %second
  store volatile i8 %x, ptr %second
  store volatile i8 %y, ptr %buf
  %xw = zext i8 %x to i24
  %yw = zext i8 %y to i24
  %left = add i24 %a, %xw
  %right = add i24 %b, %yw
  %sum = xor i24 %left, %right
  ret i24 %sum
}
