; NOTE: Do not autogenerate
; RUN: llc -mtriple=ez80 -O2 -verify-machineinstrs < %s | FileCheck %s

; KhiCAS selects the ASCII digits '1' and '0'. The generic combiner
; canonicalizes consecutive constants to an add of a zero-extended i1.
; Turning that add back into a select would make the combiner loop.
; CHECK-LABEL: _ascii_digit:
; CHECK: ld {{[a-z]+}}, 48
; CHECK: add
; CHECK: ret
define i16 @ascii_digit(i16 %x) optsize {
  %c = icmp eq i16 %x, 0
  %r = select i1 %c, i16 49, i16 48
  ret i16 %r
}
