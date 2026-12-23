; NOTE: Do not autogenerate
; RUN: llc -mtriple=ez80 -verify-machineinstrs -stop-after=legalizer < %s | FileCheck %s
; RUN: llc -mtriple=ez80 -verify-machineinstrs < %s | FileCheck %s --check-prefix=ASM
; RUN: llc -mtriple=ez80-code16 -verify-machineinstrs < %s | FileCheck %s --check-prefix=ASM16
; RUN: llc -mtriple=z80 -verify-machineinstrs < %s | FileCheck %s --check-prefix=ASM16

; (bits - 1) <u 0x7f800000 excludes both zeros and includes +infinity.
; CHECK-LABEL: name: positive
; CHECK: CALL24 &_lsub_1,
; CHECK: G_CONSTANT i24 -8388608
; CHECK: G_CONSTANT i8 127
; CHECK: CALL24 &_lcmpu,
; CHECK: SetCC 3, implicit $f
; ASM-LABEL: positive:
; ASM: call __lsub_1
; ASM: call __lcmpu
; ASM-NOT: call
; ASM: ret
; ASM16-LABEL: positive:
; ASM16: call __lsub
; ASM16: call __lcmpu
; ASM16-NOT: call
; ASM16: ret
define i1 @positive(float %a) minsize optsize {
  %r = fcmp ogt float %a, -0.0
  ret i1 %r
}

; Flip the sign bit and use _lsub_1 on ADL; 16-bit uses a single __lsub.
; CHECK-LABEL: name: negative
; CHECK: G_XOR
; CHECK: CALL24 &_lsub_1,
; CHECK: CALL24 &_lcmpu,
; CHECK: SetCC 3, implicit $f
; ASM-LABEL: negative:
; ASM: xor a, 128
; ASM: call __lsub_1
; ASM: call __lcmpu
; ASM-NOT: call
; ASM: ret
; ASM16-LABEL: negative:
; ASM16: call __lsub
; ASM16: call __lcmpu
; ASM16-NOT: call
; ASM16: ret
define i1 @negative(float %a) {
  %r = fcmp olt float %a, 0.0
  ret i1 %r
}

; For >= 0 accept [0, +inf] and the isolated encoding of negative zero.
; CHECK-LABEL: name: nonnegative
; CHECK: G_CONSTANT i24 -8388607
; CHECK: G_CONSTANT i8 127
; CHECK: CALL24 &_lcmpu,
; CHECK: SetCC 3, implicit $f
; CHECK: G_CONSTANT i24 0
; CHECK: G_CONSTANT i8 -128
; CHECK: CALL24 &_lcmpu,
; CHECK: SetCC 1, implicit $f
; CHECK: G_OR
define i1 @nonnegative(float %a) {
  %r = fcmp oge float %a, 0.0
  ret i1 %r
}

; Constant on the left. Encodings in [0xbf800001, 0xff800000] match.
; CHECK-LABEL: name: below_minus_one
; CHECK: G_CONSTANT i24 -8388607
; CHECK: G_CONSTANT i8 -65
; CHECK: CALL24 &_lsub,
; CHECK: G_CONSTANT i24 0
; CHECK: G_CONSTANT i8 64
; CHECK: CALL24 &_lcmpu,
; CHECK: SetCC 3, implicit $f
define i1 @below_minus_one(float %a) {
  %r = fcmp ogt float -1.0, %a
  ret i1 %r
}

; x <= 1 accepts both signs, flipping bit 31 instead of calling __lsub.
; CHECK-LABEL: name: at_most_one
; CHECK-NOT: CALL24 &_lsub,
; CHECK: G_XOR
; CHECK: G_CONSTANT i24 -8388607
; CHECK: G_CONSTANT i8 127
; CHECK: CALL24 &_lcmpu,
; CHECK: G_CONSTANT i8 63
; CHECK: CALL24 &_lcmpu,
; CHECK: G_OR
; ASM-LABEL: at_most_one:
; ASM: xor a, 128
; ASM: call __lcmpu
; ASM: call __lcmpu
; ASM-NOT: call
; ASM: ret
; ASM16-LABEL: at_most_one:
; ASM16: xor a, 128
; ASM16: call __lcmpu
; ASM16: call __lcmpu
; ASM16-NOT: call
; ASM16: ret
define i1 @at_most_one(float %a) {
  %r = fcmp ole float %a, 1.0
  ret i1 %r
}

; Unordered < 1 is the negation of ordered >= 1: a single shifted range test.
; CHECK-LABEL: name: unordered
; CHECK: CALL24 &_lsub,
; CHECK: CALL24 &_lcmpu,
; CHECK: SetCC 2, implicit $f
; ASM-LABEL: unordered:
; ASM: call __lsub
; ASM: call __lcmpu
; ASM-NOT: call
; ASM: ret
define i1 @unordered(float %a) {
  %r = fcmp ult float %a, 1.0
  ret i1 %r
}

; Crossing-zero unordered > 1 inverts both range checks and ANDs them.
; CHECK-LABEL: name: unordered_crossing
; CHECK-NOT: CALL24 &_lsub,
; CHECK: G_XOR
; CHECK: CALL24 &_lcmpu,
; CHECK: SetCC 2, implicit $f
; CHECK: CALL24 &_lcmpu,
; CHECK: SetCC 2, implicit $f
; CHECK: G_AND
define i1 @unordered_crossing(float %a) {
  %r = fcmp ugt float %a, 1.0
  ret i1 %r
}

; Ordered == 0 clears the sign bit and tests against zero.
; CHECK-LABEL: name: eq_zero
; CHECK: G_AND
; CHECK: CALL24 &_lcmpzero,
; CHECK: SetCC 1, implicit $f
; ASM-LABEL: eq_zero:
; ASM: res 7, e
; ASM: call __lcmpzero
; ASM-NOT: call
; ASM: ret
define i1 @eq_zero(float %a) {
  %r = fcmp oeq float %a, 0.0
  ret i1 %r
}

; Unordered != 1 is a direct integer inequality against 0x3f800000.
; CHECK-LABEL: name: une_one
; CHECK: G_CONSTANT i24 -8388608
; CHECK: G_CONSTANT i8 63
; CHECK: CALL24 &_lcmpu,
; CHECK: SetCC 0, implicit $f
define i1 @une_one(float %a) {
  %r = fcmp une float %a, 1.0
  ret i1 %r
}

; Ordered != 0 checks (|x| - 1) <u +inf.
; CHECK-LABEL: name: one_zero
; CHECK: G_AND
; CHECK: CALL24 &_lsub_1,
; CHECK: CALL24 &_lcmpu,
; CHECK: SetCC 3, implicit $f
; ASM-LABEL: one_zero:
; ASM: res 7, e
; ASM: call __lsub_1
; ASM: call __lcmpu
; ASM-NOT: call
; ASM: ret
define i1 @one_zero(float %a) {
  %r = fcmp one float %a, 0.0
  ret i1 %r
}

; Ordered != 1 checks ordered (|x| <= +inf) AND x != 1.0.
; CHECK-LABEL: name: one_one
; CHECK: G_AND
; CHECK: CALL24 &_lcmpu,
; CHECK: SetCC 3, implicit $f
; CHECK: CALL24 &_lcmpu,
; CHECK: SetCC 0, implicit $f
; CHECK: G_AND
define i1 @one_one(float %a) {
  %r = fcmp one float %a, 1.0
  ret i1 %r
}

; nnan alone still avoids signed-zero canonicalization via integer ranges.
; ASM-LABEL: nnan_only:
; ASM: call __lsub_1
; ASM: call __lcmpu
; ASM-NOT: call
; ASM: ret
define i1 @nnan_only(float %a) {
  %r = fcmp nnan olt float %a, 0.0
  ret i1 %r
}

; nnan + nsz retains the single-call __fcmp path.
; ASM-LABEL: nnan_nsz:
; ASM: call __fcmp
; ASM-NOT: call
; ASM: ret
define i1 @nnan_nsz(float %a) {
  %r = fcmp nnan nsz olt float %a, 0.0
  ret i1 %r
}

; ASM-LABEL: infinite_bound:
; ASM: call __fcmp
define i1 @infinite_bound(float %a) {
  %r = fcmp olt float %a, 0x7FF0000000000000
  ret i1 %r
}
