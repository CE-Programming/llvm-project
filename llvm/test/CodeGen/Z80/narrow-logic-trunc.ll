; NOTE: Do not autogenerate
; RUN: llc -mtriple=ez80 -O0 -verify-machineinstrs -stop-after=z80-prelegalizer-combiner %s -o - | FileCheck %s
; RUN: llc -mtriple=z80 -O0 -verify-machineinstrs -stop-after=z80-prelegalizer-combiner %s -o - | FileCheck %s

; Before legalization, narrowing a single-use logic op must not be undone
; by hoisting it through the two truncations, even for a non-native i32.
define i32 @mask(ptr %p) noinline optnone {
; CHECK-LABEL: name: mask
; CHECK: :_(s32) = G_AND
  %v = load i64, ptr %p, align 1
  %op = and i64 %v, 255
  %result = trunc i64 %op to i32
  ret i32 %result
}

define i32 @set_bits(ptr %p) noinline optnone {
; CHECK-LABEL: name: set_bits
; CHECK: :_(s32) = G_OR
  %v = load i64, ptr %p, align 1
  %op = or i64 %v, 255
  %result = trunc i64 %op to i32
  ret i32 %result
}

define i32 @flip_bits(ptr %p) noinline optnone {
; CHECK-LABEL: name: flip_bits
; CHECK: :_(s32) = G_XOR
  %v = load i64, ptr %p, align 1
  %op = xor i64 %v, 255
  %result = trunc i64 %op to i32
  ret i32 %result
}
