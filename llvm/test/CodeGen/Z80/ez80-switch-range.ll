; RUN: llc -mtriple=ez80-none-elf -z80-gas-style < %s | FileCheck %s
; Whitespace is a range (9 through 13) plus a single value (32).
; A variable 24-bit shift and mask would require two runtime calls.
define ptr @skip_space(ptr %s) minsize optsize {
; CHECK-LABEL: _skip_space:
; CHECK-NOT: call {{.*}}__ishl
; CHECK-NOT: call {{.*}}__iand
; CHECK: cp a, 5
; CHECK: cp a, 32
; CHECK-NOT: call {{.*}}__ishl
; CHECK-NOT: call {{.*}}__iand
; CHECK: ret
entry:
  br label %loop
loop:
  %p = phi ptr [ %s, %entry ], [ %next, %advance ]
  %ch = load i8, ptr %p
  switch i8 %ch, label %done [
    i8 32, label %advance
    i8 13, label %advance
    i8 12, label %advance
    i8 11, label %advance
    i8 10, label %advance
    i8 9, label %advance
  ]
advance:
  %next = getelementptr i8, ptr %p, i24 1
  br label %loop
done:
  ret ptr %p
}
