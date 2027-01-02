; NOTE: Do not autogenerate
; RUN: llc -mtriple=ez80 -O2 -verify-machineinstrs -stop-after=irtranslator %s -o - | FileCheck %s --check-prefixes=CHECK,ADL
; RUN: llc -mtriple=z80 -O2 -verify-machineinstrs -stop-after=irtranslator %s -o - | FileCheck %s --check-prefixes=CHECK,SHORT
; RUN: llc -mtriple=ez80 -O2 -verify-machineinstrs %s -o /dev/null
; RUN: llc -mtriple=z80 -O2 -verify-machineinstrs %s -o /dev/null

; Use the complete argument register for the call even when only the low
; byte or word needs to be defined. Explicit sign/zero extensions still apply.
declare cc136 void @narrow(ptr, i8, i16)
declare cc136 void @extended(i8 signext, i8 zeroext)
declare cc136 void @boolean(i1)

define void @caller(ptr %p, i8 %b, i16 %w) {
; CHECK-LABEL: name: caller
; ADL: [[B:%[0-9]+]]:r24 = INSERT_SUBREG {{.*}}(s8), %subreg.sub_low
; ADL: $ude = COPY [[B]]
; ADL: [[W:%[0-9]+]]:r24 = INSERT_SUBREG {{.*}}(s16), %subreg.sub_short
; ADL: $ubc = COPY [[W]]
; ADL: CALL24 @narrow, {{.*}}implicit $uhl, implicit $ude, implicit $ubc
; SHORT: [[B:%[0-9]+]]:r16 = INSERT_SUBREG {{.*}}(s8), %subreg.sub_low
; SHORT: $de = COPY [[B]]
; SHORT: $bc = COPY {{.*}}(s16)
; SHORT: CALL16 @narrow, {{.*}}implicit $hl, implicit $de, implicit $bc
  call cc136 void @narrow(ptr %p, i8 %b, i16 %w)
  ret void
}

define void @extensions(i8 %b, i1 %flag) {
; CHECK-LABEL: name: extensions
; CHECK: G_SEXT
; CHECK: G_ZEXT
; CHECK: CALL{{16|24}} @extended
; CHECK: CALL{{16|24}} @boolean
  call cc136 void @extended(i8 signext %b, i8 zeroext %b)
  call cc136 void @boolean(i1 %flag)
  ret void
}
