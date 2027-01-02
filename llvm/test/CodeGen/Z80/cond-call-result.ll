; NOTE: Do not autogenerate
; RUN: llc -mtriple=ez80 -O2 -verify-machineinstrs < %s | FileCheck %s

; The join must lose the bypass edge and its PHI input together. The
; conditional call leaves the fallback in HL when the condition is false.
@value = external global i24
declare i24 @foo()

define i24 @call_or_default(i8 %x) optsize minsize {
; CHECK-LABEL: _call_or_default:
; CHECK:       ld hl, (_value)
; CHECK:       call nz, _foo
; CHECK:       ret
entry:
  %fallback = load volatile i24, ptr @value
  %c = icmp eq i8 %x, 0
  br i1 %c, label %done, label %do

do:
  %r = call i24 @foo()
  br label %done

done:
  %v = phi i24 [ %fallback, %entry ], [ %r, %do ]
  ret i24 %v
}
