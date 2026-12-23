; NOTE: Do not autogenerate
; RUN: llc -mtriple=ez80 -verify-machineinstrs < %s | FileCheck %s
; RUN: llc -mtriple=ez80-code16 -verify-machineinstrs < %s | FileCheck %s --check-prefix=SHORT
; RUN: opt -mtriple=ez80 -passes='print<cost-model>' -cost-kind=all -disable-output %s 2>&1 | FileCheck %s --check-prefix=COST

; COST: costs of 6 for: %r = lshr i8 %a, 4
; COST: costs of 4 for: %r = lshr i8 %a, 6

; CHECK-LABEL: high_nibble:
; CHECK:      ld a, (ix + 6)
; CHECK-COUNT-4: rrca
; CHECK-NEXT: and a, 15
; CHECK-NEXT: pop ix
; SHORT-LABEL: high_nibble:
; SHORT: call __bshru
define i8 @high_nibble(i8 %a) minsize optsize {
  %r = lshr i8 %a, 4
  ret i8 %r
}

; CHECK-LABEL: top_two:
; CHECK:      rlca
; CHECK-NEXT: rlca
; CHECK-NEXT: and a, 3
; CHECK-NEXT: ret
define i8 @top_two(i8 %a) {
  %r = lshr i8 %a, 6
  ret i8 %r
}

; A promoted table index still needs a fully defined 24-bit result.
; CHECK-LABEL: table_index:
; CHECK-COUNT-4: rrca
; CHECK-NEXT: and a, 15
; CHECK-NEXT: sbc hl, hl
; CHECK-NEXT: ld l, a
; CHECK-NEXT: ret
define i24 @table_index(i8 %a) {
  %z = zext i8 %a to i24
  %r = lshr i24 %z, 4
  ret i24 %r
}

; The two users of the product must share its low byte.
; CHECK-LABEL: fold_product:
; CHECK:      mlt hl
; CHECK-NEXT: ld a, l
; CHECK-COUNT-3: rrca
; CHECK-NEXT: and a, 31
; CHECK-NEXT: xor a, l
; CHECK-NEXT: ret
define i8 @fold_product(i24 %a) {
  %x = mul i24 %a, 151
  %s = lshr i24 %x, 3
  %m = and i24 %s, 31
  %r = xor i24 %m, %x
  %t = trunc i24 %r to i8
  ret i8 %t
}

; The mask also demands bit 8 of the input.
; CHECK-LABEL: keep_high:
; CHECK: call __ishru
; CHECK: and a, 63
define i8 @keep_high(i24 %a) minsize optsize {
  %s = lshr i24 %a, 3
  %m = and i24 %s, 63
  %r = xor i24 %m, %a
  %t = trunc i24 %r to i8
  ret i8 %t
}

; CHECK-LABEL: variable_shift:
; CHECK: call __bshru
define i8 @variable_shift(i8 %a, i8 %b) {
  %s = lshr i8 %a, %b
  ret i8 %s
}

; CHECK-LABEL: signed_shift:
; CHECK: call __bshrs
define i8 @signed_shift(i8 %a) {
  %s = ashr i8 %a, 4
  ret i8 %s
}

; CHECK-LABEL: masked_shift_i16:
; CHECK-COUNT-3: rrca
; CHECK-NEXT: and a, 31
; CHECK-NEXT: ld l, a
; CHECK-NEXT: ld h, 0
; CHECK-NEXT: ret
define i16 @masked_shift_i16(i16 %a) {
  %s = lshr i16 %a, 3
  %m = and i16 %s, 31
  ret i16 %m
}

; CHECK-LABEL: zext_i16_shift:
; CHECK-COUNT-4: rrca
; CHECK-NEXT: and a, 15
; CHECK-NEXT: ld l, a
; CHECK-NEXT: ld h, 0
; CHECK-NEXT: ret
define i16 @zext_i16_shift(i8 %a) {
  %z = zext i8 %a to i16
  %r = lshr i16 %z, 4
  ret i16 %r
}

; CHECK-LABEL: masked_ashr:
; CHECK-COUNT-3: rlca
; CHECK-NEXT: and a, 7
; CHECK-NEXT: ret
define i8 @masked_ashr(i24 %a) {
  %s = ashr i24 %a, 5
  %m = and i24 %s, 7
  %t = trunc i24 %m to i8
  ret i8 %t
}
