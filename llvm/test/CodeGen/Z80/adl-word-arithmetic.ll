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

; CHECK-LABEL: _inc_if_commuted:
; CHECK: jr nc,
; CHECK: inc.sis
; CHECK: ret
define i16 @inc_if_commuted(i8 %base8, i16 %x, i16 %y) optsize {
  %c = icmp ult i16 %x, %y
  %b = zext i1 %c to i16
  %base = zext i8 %base8 to i16
  %r = add i16 %b, %base
  ret i16 %r
}

; CHECK-LABEL: _dec_if:
; CHECK: jr nc,
; CHECK: dec.sis
; CHECK: ret
define i16 @dec_if(i16 %base, i16 %x, i16 %y) optsize {
  %c = icmp ult i16 %x, %y
  %b = zext i1 %c to i16
  %r = sub i16 %base, %b
  ret i16 %r
}

; CHECK-LABEL: _dec_if_sext:
; CHECK: jr nz,
; CHECK: dec.sis
; CHECK: ret
define i16 @dec_if_sext(i16 %base, i16 %x) optsize {
  %c = icmp eq i16 %x, 0
  %b = sext i1 %c to i16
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

; CHECK-LABEL: _set_if_bit0:
; CHECK: bit 7,
; CHECK: jr z,
; CHECK: set 0, l
; CHECK: ret
define i16 @set_if_bit0(i16 %base, i16 %x) optsize {
  %c = icmp slt i16 %x, 0
  %b = zext i1 %c to i16
  %r = or i16 %base, %b
  ret i16 %r
}

; CHECK-LABEL: _inc_if_24:
; CHECK: jr nc,
; CHECK: inc de
; CHECK: ret
define i24 @inc_if_24(i24 %base, i24 %x, i24 %y) optsize {
  %c = icmp ult i24 %x, %y
  %b = zext i1 %c to i24
  %r = add i24 %base, %b
  ret i24 %r
}

; CHECK-LABEL: _set_if_24:
; CHECK: jp p,
; CHECK: set 1,
; CHECK: ret
define i24 @set_if_24(i24 %base, i24 %x) optsize {
  %c = icmp slt i24 %x, 0
  %b = zext i1 %c to i24
  %v = shl i24 %b, 9
  %r = or i24 %base, %v
  ret i24 %r
}

; CHECK-LABEL: _set_if_8:
; CHECK-NOT: call __bshl
; CHECK: bit 7,
; CHECK: jr z,
; CHECK: set 3, a
; CHECK: ret
define i8 @set_if_8(i8 %base, i8 %x) optsize {
  %c = icmp slt i8 %x, 0
  %b = zext i1 %c to i8
  %v = shl i8 %b, 3
  %r = or i8 %base, %v
  ret i8 %r
}

; CHECK-LABEL: _or_disjoint_512:
; CHECK-NOT: add
; CHECK: set 1,
; CHECK: ret
define i16 @or_disjoint_512(i16 %x) optsize {
  %m = and i16 %x, -513
  %r = or i16 %m, 512
  ret i16 %r
}

; CHECK-LABEL: _or_disjoint_1:
; CHECK-NOT: set 0,
; CHECK: inc.sis
; CHECK: ret
define i16 @or_disjoint_1(i16 %x) optsize {
  %m = and i16 %x, -2
  %r = or i16 %m, 1
  ret i16 %r
}

; CHECK-LABEL: _or_disjoint_24_512:
; CHECK-NOT: add
; CHECK: set 1,
; CHECK: ret
define i24 @or_disjoint_24_512(i24 %x) optsize {
  %m = and i24 %x, -513
  %r = or i24 %m, 512
  ret i24 %r
}

; CHECK-LABEL: _or_disjoint_8_4:
; CHECK-NOT: add
; CHECK: set 2,
; CHECK: ret
define i8 @or_disjoint_8_4(i8 %x) optsize {
  %m = and i8 %x, -5
  %r = or i8 %m, 4
  ret i8 %r
}

; Selecting consecutive constants canonicalizes to an add of a zero/sign-extended
; i1 in the generic combiner; turning that add back into a select would loop.
; CHECK-LABEL: _ascii_digit:
; CHECK: ld {{[a-z]+}}, 48
; CHECK: add
; CHECK: ret
define i16 @ascii_digit(i16 %x) optsize {
  %c = icmp eq i16 %x, 0
  %r = select i1 %c, i16 49, i16 48
  ret i16 %r
}

; CHECK-LABEL: _ascii_digit_rev:
; CHECK: ld {{[a-z]+}}, 49
; CHECK: add
; CHECK: ret
define i16 @ascii_digit_rev(i16 %x) optsize {
  %c = icmp eq i16 %x, 0
  %r = select i1 %c, i16 48, i16 49
  ret i16 %r
}

; CHECK-LABEL: _mul15:
; CHECK-NOT: ld c, e
; CHECK-NOT: sbc
; CHECK-COUNT-6: add hl,
; CHECK: ret
define i16 @mul15(i16 %x) {
  %r = mul i16 %x, 15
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

; CHECK-LABEL: _mul63_24:
; CHECK-COUNT-6: add hl, hl
; CHECK: sbc hl,
; CHECK: ret
define i24 @mul63_24(i24 %x) {
  %r = mul i24 %x, 63
  ret i24 %r
}

; CHECK-LABEL: _mul255_size:
; CHECK-NOT: call __smulu
; CHECK-NOT: push
; CHECK: ld l, 0
; CHECK: ld h,
; CHECK: sbc hl,
; CHECK: ret
define i16 @mul255_size(i16 %x) optsize {
  %r = mul i16 %x, 255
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
