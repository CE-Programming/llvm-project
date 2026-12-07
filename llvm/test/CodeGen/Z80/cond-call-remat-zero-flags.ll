; NOTE: Do not autogenerate
; RUN: llc -mtriple=ez80 -O2 -verify-machineinstrs < %s | FileCheck %s
;
; The conditional call to @hide keeps its condition in a virtual F8 register.
; Register allocation rematerializes the zero argument next to that call, so it
; must use LD HL, 0 instead of OR A, A / SBC HL, HL, which would overwrite the
; condition while the register holding it is allocated to F.

@order = external global [49 x i8], align 1
@win = external global [49 x ptr], align 1

declare i8 @target()
declare i8 @drawA(ptr)
declare void @drawB()
declare void @hide(i8)

define void @scene() {
; CHECK-LABEL: _scene:
; CHECK:       %maybe.hide
; CHECK:       ld a, (ix - {{[0-9]+}})
; CHECK-NEXT:  or a, a
; CHECK-NEXT:  ld hl, 0
; CHECK-NEXT:  push hl
; CHECK-NEXT:  call nz, _hide
entry:
  br label %loop

loop:
  %k = phi i24 [ 0, %entry ], [ %k.next, %latch ]
  %order.addr = getelementptr inbounds nuw i8, ptr @order, i24 %k
  %w = load i8, ptr %order.addr, align 1
  %w.ext = zext i8 %w to i24
  %win.addr = getelementptr inbounds nuw ptr, ptr @win, i24 %w.ext
  %ch = load ptr, ptr %win.addr, align 1
  %t = tail call i8 @target()
  %t.zero = icmp eq i8 %t, 0
  br i1 %t.zero, label %no.target, label %has.target

no.target:
  %drawn = tail call i8 @drawA(ptr %ch)
  %drawn.nz = icmp ne i8 %drawn, 0
  %more.a = icmp samesign ult i24 %k, 48
  %continue = and i1 %drawn.nz, %more.a
  br i1 %continue, label %latch, label %exit

has.target:
  %t.ext = zext i8 %t to i24
  %h.addr = getelementptr inbounds nuw i8, ptr %ch, i24 %t.ext
  %h = load i8, ptr %h.addr, align 1
  %w.zero = icmp eq i8 %w, 0
  br i1 %w.zero, label %draw.a, label %draw.b

draw.b:
  tail call void @drawB()
  br label %maybe.hide

draw.a:
  %ignored = tail call i8 @drawA(ptr nonnull %ch)
  br label %maybe.hide

maybe.hide:
  %h.zero = icmp eq i8 %h, 0
  br i1 %h.zero, label %after.hide, label %do.hide

do.hide:
  tail call void @hide(i8 0)
  br label %after.hide

after.hide:
  %more.b = icmp samesign ult i24 %k, 48
  br i1 %more.b, label %latch, label %exit

latch:
  %k.next = add nuw nsw i24 %k, 1
  br label %loop

exit:
  ret void
}
