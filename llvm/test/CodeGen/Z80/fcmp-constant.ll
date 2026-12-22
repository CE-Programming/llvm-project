; NOTE: Do not autogenerate
; RUN: llc -mtriple=ez80 -verify-machineinstrs -stop-after=legalizer < %s | FileCheck %s
; RUN: llc -mtriple=ez80 -verify-machineinstrs < %s | FileCheck %s --check-prefix=ASM
; RUN: llc -mtriple=ez80 -verify-machineinstrs -z80-constant-fcmp=false < %s | FileCheck %s --check-prefix=OFF
; RUN: llc -mtriple=ez80-code16 -verify-machineinstrs < %s | FileCheck %s --check-prefix=OFF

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
; OFF-LABEL: positive:
; OFF: call __fcmp
define i1 @positive(float %a) minsize optsize {
  %r = fcmp ogt float %a, -0.0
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

; x <= 1 accepts both signs, excluding both NaN ranges.
; CHECK-LABEL: name: at_most_one
; CHECK: CALL24 &_lsub,
; CHECK: G_CONSTANT i24 -8388607
; CHECK: G_CONSTANT i8 127
; CHECK: CALL24 &_lcmpu,
; CHECK: G_CONSTANT i8 63
; CHECK: CALL24 &_lcmpu,
; CHECK: G_OR
define i1 @at_most_one(float %a) {
  %r = fcmp ole float %a, 1.0
  ret i1 %r
}

; ASM-LABEL: unordered:
; ASM: call __fcmp
define i1 @unordered(float %a) {
  %r = fcmp ult float %a, 1.0
  ret i1 %r
}

; ASM-LABEL: infinite_bound:
; ASM: call __fcmp
define i1 @infinite_bound(float %a) {
  %r = fcmp olt float %a, 0x7FF0000000000000
  ret i1 %r
}
