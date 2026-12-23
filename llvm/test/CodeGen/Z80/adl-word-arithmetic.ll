; NOTE: Do not autogenerate
; RUN: llc -mtriple=ez80 -O2 -verify-machineinstrs < %s | FileCheck %s

; CHECK-LABEL: _high_signed:
; CHECK-NOT: call __sshrs
; CHECK: sbc.sis hl, hl
; CHECK: ret
define i16 @high_signed(i16 %x) {
  %r = ashr i16 %x, 8
  ret i16 %r
}

; CHECK-LABEL: _top_six:
; CHECK-NOT: call __sshru
; CHECK: srl
; CHECK: srl
; CHECK: ret
define i16 @top_six(i16 %x) {
  %r = lshr i16 %x, 10
  ret i16 %r
}

; CHECK-LABEL: _top_three:
; CHECK-NOT: call __sshru
; CHECK: and a, 7
; CHECK: ret
define i16 @top_three(i16 %x) {
  %r = lshr i16 %x, 13
  ret i16 %r
}

; CHECK-LABEL: _promoted:
; CHECK: call __sshrs
define i16 @promoted(i16 %x, i24 %s) {
  %n = and i24 %s, 15
  %a = sext i16 %x to i24
  %v = ashr i24 %a, %n
  %r = trunc i24 %v to i16
  ret i16 %r
}

; CHECK-LABEL: _promoted_signed_shl:
; CHECK: call __sshl
define i16 @promoted_signed_shl(i16 %x, i24 %s) {
  %n = and i24 %s, 15
  %a = sext i16 %x to i24
  %v = shl i24 %a, %n
  %r = trunc i24 %v to i16
  ret i16 %r
}

; CHECK-LABEL: _wide_count:
; CHECK: call __ishrs
define i16 @wide_count(i16 %x, i24 %s) {
  %a = sext i16 %x to i24
  %v = ashr i24 %a, %s
  %r = trunc i24 %v to i16
  ret i16 %r
}

; CHECK-LABEL: _product_bits:
; CHECK: call __imulu
; CHECK-NOT: call __iand
; CHECK: call __ishru_1
define i16 @product_bits(i24 %x, i24 %y) optsize {
  %a = trunc i24 %x to i17
  %b = trunc i24 %y to i17
  %p = mul i17 %a, %b
  %v = lshr i17 %p, 1
  %r = trunc i17 %v to i16
  ret i16 %r
}

; CHECK-LABEL: _product_needs_mask:
; CHECK: call __imulu
; CHECK: call __iand
; CHECK: call __ishru
define i16 @product_needs_mask(i24 %x, i24 %y) optsize {
  %a = trunc i24 %x to i17
  %b = trunc i24 %y to i17
  %p = mul i17 %a, %b
  %v = lshr i17 %p, 2
  %r = trunc i17 %v to i16
  ret i16 %r
}

; CHECK-LABEL: _load_bits:
; CHECK: ld hl, (hl)
; CHECK-NOT: call __iand
; CHECK: call __ishru_1
define i16 @load_bits(ptr %src) optsize {
  %a = load i17, ptr %src, align 1
  %v = lshr i17 %a, 1
  %r = trunc i17 %v to i16
  ret i16 %r
}

; CHECK-LABEL: _odd_load_store:
; CHECK: ld hl, (hl)
; CHECK: ld (iy), hl
; CHECK: ret
define void @odd_load_store(ptr %src, ptr %dst) {
  %v = load i17, ptr %src, align 1
  store i17 %v, ptr %dst, align 1
  ret void
}
