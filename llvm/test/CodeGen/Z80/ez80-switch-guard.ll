; RUN: opt -passes=simplifycfg -verify-each -S %s | FileCheck %s
; RUN: opt -passes=simplifycfg -z80-target-cost-model=false -S %s | FileCheck %s --check-prefix=GENERIC
; RUN: opt -passes=simplifycfg %s | llc -z80-gas-style -verify-machineinstrs | FileCheck %s --check-prefix=ASM

target triple = "ez80-none-elf"
target datalayout = "e-m:z-p:24:8-p1:16:8-p2:8:8-p3:16:8-p4:24:8-i16:8-i24:8-i32:8-i48:8-i64:8-i96:8-f32:8-f64:8-a:8-n8:16:24-S8"

declare void @consume()

; A short-circuit chain skips the payload for immediate values. Speculating
; the 24-bit load would put the null check ahead of the entire switch.
; CHECK-LABEL: define void @tag(
; CHECK-NOT: load ptr
; CHECK: switch i8 %t, label %payload
; CHECK: payload:
; CHECK: %v = load ptr, ptr %p
; CHECK: icmp eq ptr %v, null
; GENERIC-LABEL: define void @tag(
; GENERIC: load ptr, ptr %p
; GENERIC: switch i8 %t
; ASM-LABEL: _tag:
; ASM: cp a, 2
; ASM: cp a, 13
; ASM: cp a, 21
; ASM: ld hl, (iy)
define void @tag(ptr noundef nonnull dereferenceable(5) %p) minsize optsize {
  %tp = getelementptr inbounds i8, ptr %p, i24 4
  %t = load i8, ptr %tp
  %a = icmp ugt i8 %t, 1
  br i1 %a, label %first, label %done
first:
  %b = icmp eq i8 %t, 21
  br i1 %b, label %done, label %second
second:
  %c = icmp eq i8 %t, 13
  br i1 %c, label %done, label %payload
payload:
  %v = load ptr, ptr %p
  %d = icmp eq ptr %v, null
  br i1 %d, label %done, label %call
call:
  call void @consume()
  br label %done
done:
  ret void
}

; Both parts of a split ADL load should stay behind the tag check.
; CHECK-LABEL: define void @wide(
; CHECK-NOT: load i32
; CHECK: switch i8 %t, label %payload
; CHECK: payload:
; CHECK: %v = load i32, ptr %p
; ASM-LABEL: _wide:
; ASM: cp a, 21
; ASM: ld hl, (iy)
; ASM: ld e, (iy + 3)
define void @wide(ptr noundef nonnull dereferenceable(5) %p) minsize optsize {
  %tp = getelementptr inbounds i8, ptr %p, i24 4
  %t = load i8, ptr %tp
  %a = icmp ugt i8 %t, 1
  br i1 %a, label %first, label %done
first:
  %b = icmp eq i8 %t, 21
  br i1 %b, label %done, label %second
second:
  %c = icmp eq i8 %t, 13
  br i1 %c, label %done, label %payload
payload:
  %v = load i32, ptr %p
  %d = icmp eq i32 %v, 0
  br i1 %d, label %done, label %call
call:
  call void @consume()
  br label %done
done:
  ret void
}

; CHECK-LABEL: define void @fp(
; CHECK-NOT: load float
; CHECK: switch i8 %t, label %payload
; CHECK: payload:
; CHECK: %v = load float, ptr %p
; ASM-LABEL: _fp:
; ASM: cp a, 21
; ASM: ld hl, (iy)
; ASM: ld e, (iy + 3)
define void @fp(ptr noundef nonnull dereferenceable(5) %p) minsize optsize {
  %tp = getelementptr inbounds i8, ptr %p, i24 4
  %t = load i8, ptr %tp
  %a = icmp ugt i8 %t, 1
  br i1 %a, label %first, label %done
first:
  %b = icmp eq i8 %t, 21
  br i1 %b, label %done, label %second
second:
  %c = icmp eq i8 %t, 13
  br i1 %c, label %done, label %payload
payload:
  %v = load float, ptr %p
  %d = fcmp oeq float %v, 0.0
  br i1 %d, label %done, label %call
call:
  call void @consume()
  br label %done
done:
  ret void
}

; The same fold is still available for an inexpensive byte load.
; CHECK-LABEL: define void @cheap(
; CHECK: %v = load i8, ptr %p
; CHECK: switch i8 %t
define void @cheap(ptr noundef nonnull dereferenceable(5) %p) minsize optsize {
  %tp = getelementptr inbounds i8, ptr %p, i24 4
  %t = load i8, ptr %tp
  %a = icmp ugt i8 %t, 1
  br i1 %a, label %first, label %done
first:
  %b = icmp eq i8 %t, 21
  br i1 %b, label %done, label %second
second:
  %c = icmp eq i8 %t, 13
  br i1 %c, label %done, label %payload
payload:
  %v = load i8, ptr %p
  %d = icmp eq i8 %v, 0
  br i1 %d, label %done, label %call
call:
  call void @consume()
  br label %done
done:
  ret void
}

; A single comparison cannot form a switch. Leave the existing branch
; folding heuristic in charge, even for the same pointer load.
; CHECK-LABEL: define void @single(
; CHECK-NOT: br i1
; CHECK: %v = load ptr, ptr %p
; CHECK: select i1
define void @single(ptr noundef nonnull dereferenceable(5) %p) minsize optsize {
  %tp = getelementptr inbounds i8, ptr %p, i24 4
  %t = load i8, ptr %tp
  %a = icmp ugt i8 %t, 1
  br i1 %a, label %payload, label %done
payload:
  %v = load ptr, ptr %p
  %d = icmp eq ptr %v, null
  br i1 %d, label %done, label %call
call:
  call void @consume()
  br label %done
done:
  ret void
}
