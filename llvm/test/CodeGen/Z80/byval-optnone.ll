; NOTE: Do not autogenerate
; RUN: llc -mtriple=ez80 -O0 -verify-machineinstrs -stop-after=legalizer %s -o - | FileCheck %s
; RUN: llc -mtriple=z80 -O0 -verify-machineinstrs -stop-after=legalizer %s -o - | FileCheck %s
; RUN: llc -mtriple=ez80 -O0 -verify-machineinstrs %s -o /dev/null

; A byval copy must not create another call frame inside the outgoing one.
%S = type { ptr }
declare void @consume(ptr byval(%S) align 1, i16)
define void @caller(ptr %p, i16 %x) noinline optnone {
; CHECK-LABEL: name: caller
; CHECK: ADJCALLSTACKDOWN
; CHECK-NOT: ADJCALLSTACK
; CHECK: G_STORE {{.*}}(s8)
; CHECK-NOT: ADJCALLSTACK
; CHECK: CALL{{16|24}} @consume
; CHECK: ADJCALLSTACKUP
  call void @consume(ptr byval(%S) align 1 %p, i16 %x)
  ret void
}

%Big = type { [12 x i8] }
declare void @consume_big(ptr byval(%Big) align 1)
define void @large_copy(ptr %p) noinline optnone {
; CHECK-LABEL: name: large_copy
; CHECK: ADJCALLSTACKDOWN
; CHECK-NOT: ADJCALLSTACK
; CHECK: LDIR{{16|24}}
; CHECK: CALL{{16|24}} @consume_big
; CHECK: ADJCALLSTACKUP
  call void @consume_big(ptr byval(%Big) align 1 %p)
  ret void
}
