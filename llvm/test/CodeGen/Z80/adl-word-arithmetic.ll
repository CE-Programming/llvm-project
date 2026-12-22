; NOTE: Do not autogenerate
; RUN: llc -mtriple=ez80 -O2 -verify-machineinstrs < %s | FileCheck %s

; CHECK-LABEL: _inc_if:
; CHECK: jr nc,
; CHECK: inc.sis
; CHECK: ret
define i16 @inc_if(i16 %base, i16 %x, i16 %y) optsize {
  %c = icmp ult i16 %x, %y
  %b = zext i1 %c to i16
  %r = add i16 %base, %b
  ret i16 %r
}

; CHECK-LABEL: _set_if:
; CHECK: bit 7,
; CHECK: jr z,
; CHECK: set 1, h
; CHECK: ret
define i16 @set_if(i16 %base, i16 %x) optsize {
  %c = icmp slt i16 %x, 0
  %b = zext i1 %c to i16
  %v = shl i16 %b, 9
  %r = or i16 %base, %v
  ret i16 %r
}

; CHECK-LABEL: _mul31:
; CHECK-COUNT-5: add hl, hl
; CHECK: sbc hl,
; CHECK: ret
define i16 @mul31(i16 %x) {
  %r = mul i16 %x, 31
  ret i16 %r
}

; CHECK-LABEL: _high_signed:
; CHECK-NOT: call __sshrs
; CHECK: sbc.sis hl, hl
; CHECK: ret
define i16 @high_signed(i16 %x) {
  %r = ashr i16 %x, 8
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

; CHECK-LABEL: _word_square:
; CHECK: mlt
define i16 @word_square(i16 %x) optsize {
  %p = mul nuw i16 %x, %x
  ret i16 %p
}

; CHECK-LABEL: _wrapping_square:
; CHECK: call __smulu
define i16 @wrapping_square(i16 %x) optsize {
  %p = mul i16 %x, %x
  ret i16 %p
}

; CHECK-LABEL: _neighbors:
; CHECK: mlt
; CHECK: srl
; CHECK: rr
define i16 @neighbors(i16 %x) optsize {
  %n = and i16 %x, 255
  %prev = add i16 %n, -1
  %a = zext i16 %n to i17
  %b = zext i16 %prev to i17
  %p = mul i17 %b, %a
  %v = lshr i17 %p, 1
  %r = trunc i17 %v to i16
  ret i16 %r
}

; CHECK-LABEL: _offset_neighbors:
; CHECK: mlt
; CHECK: srl
; CHECK: rr
define i16 @offset_neighbors(i16 %x) optsize {
  %n = and i16 %x, 255
  %u = add i16 %n, -1
  %v = add i16 %n, -2
  %a = zext nneg i16 %u to i17
  %b = zext i16 %v to i17
  %p = mul i17 %a, %b
  %s = lshr i17 %p, 1
  %r = trunc i17 %s to i16
  ret i16 %r
}

; CHECK-LABEL: _offset_may_underflow:
; CHECK: call __imulu
define i16 @offset_may_underflow(i16 %x) optsize {
  %n = and i16 %x, 255
  %u = add i16 %n, -1
  %v = add i16 %n, -2
  %a = zext i16 %u to i17
  %b = zext i16 %v to i17
  %p = mul i17 %a, %b
  %s = lshr i17 %p, 1
  %r = trunc i17 %s to i16
  ret i16 %r
}
