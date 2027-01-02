; RUN: llc -mtriple=ez80 -O2 -verify-machineinstrs -z80-gas-style %s -o - | FileCheck %s

; The low triple becomes select %c, -1, 65535 during legalization.
; Replacing it with a wide G_OR afterwards leaves an unselectable instruction.
define i32 @mask(i8 %x) optsize minsize {
; CHECK-LABEL: _mask:
; CHECK: cp a, -64
; CHECK: ld hl, 65535
; CHECK: sbc hl, hl
; CHECK: ld e, 0
; CHECK: ret
  %c = icmp ugt i8 %x, -65
  %m = select i1 %c, i32 16777215, i32 65535
  ret i32 %m
}

; The all-ones/zero pair still folds to a sign extension.
define i24 @sign(i8 %x) {
; CHECK-LABEL: _sign:
; CHECK: sbc hl, hl
; CHECK: ret
  %c = icmp ugt i8 %x, -65
  %m = select i1 %c, i24 -1, i24 0
  ret i24 %m
}
