; RUN: llc -mtriple=ez80 -O0 -verify-machineinstrs -stop-after=legalizer %s -o - | FileCheck %s

; The all-ones operand of a NOT can be on either side. At -O0 nothing moves
; the constant to the right before legalization, so the subtraction that
; replaces the NOT must use the matched value and not the first operand.

; CHECK-LABEL: name: not_lhs_i24
; CHECK: [[X:%[0-9]+]]:_(s24) = G_LOAD
; CHECK: [[ONES:%[0-9]+]]:_(s24) = G_CONSTANT i24 -1
; CHECK: :_(s24) = G_SUB [[ONES]]{{(:_)?}}, [[X]]
define i24 @not_lhs_i24(i24 %x) noinline optnone {
  %r = xor i24 -1, %x
  ret i24 %r
}

; CHECK-LABEL: name: not_rhs_i24
; CHECK: [[X:%[0-9]+]]:_(s24) = G_LOAD
; CHECK: [[ONES:%[0-9]+]]:_(s24) = G_CONSTANT i24 -1
; CHECK: :_(s24) = G_SUB [[ONES]]{{(:_)?}}, [[X]]
define i24 @not_rhs_i24(i24 %x) noinline optnone {
  %r = xor i24 %x, -1
  ret i24 %r
}
