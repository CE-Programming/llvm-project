; RUN: opt -passes='simplifycfg<switch-to-lookup>' -verify-each -S %s | FileCheck %s
; RUN: opt -passes='simplifycfg<switch-to-lookup>' -z80-target-cost-model=false -S %s | FileCheck %s --check-prefix=GENERIC
; RUN: opt -passes='simplifycfg<switch-to-lookup>' %s | llc -z80-gas-style -verify-machineinstrs | FileCheck %s --check-prefix=ASM

target triple = "ez80-none-elf"
target datalayout = "e-m:z-p:24:8-p1:16:8-p2:8:8-p3:16:8-p4:24:8-i16:8-i24:8-i32:8-i48:8-i64:8-i96:8-f32:8-f64:8-a:8-n8:16:24-S8"

; Returning t > 1 && t != 13 && t != 21 can become a bitmap even when
; switch lowering already avoids bit tests. Cost the i22 shift as i24.
; CHECK-LABEL: define i1 @return_tags(
; CHECK: switch i8 %t
; GENERIC-LABEL: define i1 @return_tags(
; GENERIC: lshr i22 2088956,
; ASM-LABEL: _return_tags:
; ASM-NOT: call {{.*}}__ishru
; ASM: cp a, 2
; ASM: cp a, 13
; ASM: cp a, 21
; ASM: ret
define i1 @return_tags(i8 %t) minsize optsize {
entry:
  switch i8 %t, label %take [
    i8 0, label %skip
    i8 1, label %skip
    i8 13, label %skip
    i8 21, label %skip
  ]
skip:
  br label %ret
take:
  br label %ret
ret:
  %v = phi i1 [ false, %skip ], [ true, %take ]
  ret i1 %v
}

declare void @side_effect()

; The default has a side effect. Even though the other cases all produce
; the same constant, a table needs a variable shift to test for holes.
; CHECK-LABEL: define i8 @holes(
; CHECK: switch i8 %t
; GENERIC-LABEL: define i8 @holes(
; GENERIC: lshr i8 79, %t
; ASM-LABEL: _holes:
; ASM-NOT: call {{.*}}__bshru
; ASM: cp a, 4
; ASM: cp a, 6
; ASM: call {{.*}}_side_effect
define i8 @holes(i8 %t) minsize optsize {
entry:
  switch i8 %t, label %other [
    i8 0, label %skip
    i8 1, label %skip
    i8 6, label %skip
    i8 3, label %skip
    i8 2, label %skip
  ]
skip:
  br label %ret
other:
  call void @side_effect()
  br label %ret
ret:
  %v = phi i8 [ 1, %skip ], [ 2, %other ]
  ret i8 %v
}

; A helper costs four bytes but eleven throughput units. Eight isolated
; cases should use a bitmap for size and comparisons for speed.
; CHECK-LABEL: define i1 @size_tags(
; CHECK: lshr i24
define i1 @size_tags(i8 %t) optsize {
entry:
  switch i8 %t, label %take [
    i8 0, label %skip
    i8 3, label %skip
    i8 7, label %skip
    i8 10, label %skip
    i8 12, label %skip
    i8 15, label %skip
    i8 18, label %skip
    i8 23, label %skip
  ]
skip:
  br label %ret
take:
  br label %ret
ret:
  %v = phi i1 [ true, %skip ], [ false, %take ]
  ret i1 %v
}

; CHECK-LABEL: define i1 @speed_tags(
; CHECK: switch i8
define i1 @speed_tags(i8 %t) {
entry:
  switch i8 %t, label %take [
    i8 0, label %skip
    i8 3, label %skip
    i8 7, label %skip
    i8 10, label %skip
    i8 12, label %skip
    i8 15, label %skip
    i8 18, label %skip
    i8 23, label %skip
  ]
skip:
  br label %ret
take:
  br label %ret
ret:
  %v = phi i1 [ true, %skip ], [ false, %take ]
  ret i1 %v
}

; The input can be wider than the bitmap after stride reduction.
; CHECK-LABEL: define i1 @wide_tags(
; CHECK: lshr i8
define i1 @wide_tags(i24 %t) optsize minsize {
entry:
  switch i24 %t, label %take [
    i24 0, label %skip
    i24 3, label %skip
    i24 4, label %skip
    i24 7, label %skip
  ]
skip:
  br label %ret
take:
  br label %ret
ret:
  %v = phi i1 [ true, %skip ], [ false, %take ]
  ret i1 %v
}

; A long comparison chain can cost more than the shift.
; CHECK-LABEL: define i1 @many_tags(
; CHECK: lshr i22
define i1 @many_tags(i8 %t) minsize optsize {
entry:
  switch i8 %t, label %take [
    i8 0, label %skip
    i8 1, label %skip
    i8 3, label %skip
    i8 5, label %skip
    i8 6, label %skip
    i8 9, label %skip
    i8 10, label %skip
    i8 12, label %skip
    i8 15, label %skip
    i8 16, label %skip
    i8 19, label %skip
    i8 21, label %skip
  ]
skip:
  br label %ret
take:
  br label %ret
ret:
  %v = phi i1 [ false, %skip ], [ true, %take ]
  ret i1 %v
}

; Preserve the bounds check and bitmap for an offset character class.
; CHECK-LABEL: define i1 @offset(
; CHECK: sub i8 %t, 65
; CHECK: lshr i16
define i1 @offset(i8 %t) minsize optsize {
entry:
  switch i8 %t, label %take [
    i8 65, label %skip
    i8 66, label %skip
    i8 68, label %skip
    i8 80, label %skip
  ]
skip:
  br label %ret
take:
  br label %ret
ret:
  %v = phi i1 [ true, %skip ], [ false, %take ]
  ret i1 %v
}

; Two cases differing by a single bit need only a constant mask.
; CHECK-LABEL: define i1 @pair(
; CHECK: and i8 {{.*}}, -9
define i1 @pair(i8 %t) minsize optsize {
entry:
  switch i8 %t, label %take [
    i8 13, label %skip
    i8 21, label %skip
  ]
skip:
  br label %ret
take:
  br label %ret
ret:
  %v = phi i1 [ true, %skip ], [ false, %take ]
  ret i1 %v
}
