; NOTE: Do not autogenerate
; RUN: llc -mtriple=ez80 -verify-machineinstrs %s -o /dev/null

; Folding the split i48 values constrains the replacement register class.
; Its existing CSE entries must be updated for that class change.

source_filename = "llvm-link"
target datalayout = "e-m:z-p:24:8-p1:16:8-p2:8:8-p3:16:8-p4:24:8-i16:8-i24:8-i32:8-i48:8-i64:8-i96:8-f32:8-f64:8-a:8-n8:16:24-S8"
target triple = "ez80"

; Function Attrs: minsize optsize
declare dso_local i32 @random() local_unnamed_addr #0

; Function Attrs: minsize nounwind optsize
define dso_local range(i24 0, 417) i24 @test_i48mulhu() local_unnamed_addr #1 {
  br label %1

1:                                                ; preds = %37, %0
  %2 = phi i24 [ 0, %0 ], [ %39, %37 ]
  %3 = icmp eq i24 %2, 256
  br i1 %3, label %40, label %4

4:                                                ; preds = %1
  %5 = tail call i32 @random() #3
  %6 = tail call i32 @random() #3
  %7 = and i32 %6, 65535
  %8 = zext nneg i32 %7 to i48
  %9 = shl nuw i48 %8, 32
  %10 = zext i32 %5 to i48
  %11 = or disjoint i48 %9, %10
  %12 = tail call i32 @random() #3
  %13 = tail call i32 @random() #3
  %14 = and i32 %13, 65535
  %15 = zext nneg i32 %14 to i48
  %16 = shl nuw i48 %15, 32
  %17 = zext i32 %12 to i48
  %18 = or disjoint i48 %16, %17
  %19 = and i48 %10, 16777215
  %20 = lshr i48 %11, 24
  %21 = and i48 %17, 16777215
  %22 = lshr i48 %18, 24
  %23 = mul nuw i48 %22, %20
  %24 = mul nuw i48 %22, %19
  %25 = mul nuw i48 %20, %21
  %26 = mul nuw i48 %21, %19
  %27 = lshr i48 %26, 24
  %28 = add nuw i48 %25, %27
  %29 = and i48 %24, 16777215
  %30 = add nuw i48 %28, %29
  %31 = lshr i48 %30, 24
  %32 = lshr i48 %24, 24
  %33 = add nuw i48 %32, %23
  %34 = add nuw i48 %33, %31
  %35 = tail call i48 @CRT_i48mulhu(i48 noundef %11, i48 noundef %18) #3
  %36 = icmp eq i48 %34, %35
  br i1 %36, label %37, label %72

37:                                               ; preds = %4
  %38 = tail call fastcc i1 @test_A_UBC_UIY_UIX() #4
  %39 = add nuw nsw i24 %2, 1
  br i1 %38, label %1, label %72, !llvm.loop !6

40:                                               ; preds = %1, %69
  %41 = phi i24 [ %71, %69 ], [ 0, %1 ]
  %42 = icmp eq i24 %41, 256
  br i1 %42, label %72, label %43

43:                                               ; preds = %40
  %44 = tail call i32 @random() #3
  %45 = tail call i32 @random() #3
  %46 = and i32 %45, 65535
  %47 = zext nneg i32 %46 to i48
  %48 = shl nuw i48 %47, 32
  %49 = zext i32 %44 to i48
  %50 = or disjoint i48 %48, %49
  %51 = tail call i32 @random() #3
  %52 = trunc i32 %51 to i8
  %53 = and i8 %52, 15
  %54 = zext nneg i8 %53 to i48
  %55 = and i48 %49, 16777215
  %56 = lshr i48 %50, 24
  %57 = mul nuw nsw i48 %56, %54
  %58 = mul nuw nsw i48 %55, %54
  %59 = lshr i48 %58, 24
  %60 = add nuw nsw i48 %57, %59
  %61 = lshr i48 %60, 24
  %62 = tail call i48 @CRT_i48mulhu(i48 noundef %50, i48 noundef %54) #3
  %63 = icmp eq i48 %61, %62
  br i1 %63, label %64, label %72

64:                                               ; preds = %43
  %65 = tail call fastcc i1 @test_A_UBC_UIY_UIX() #4
  br i1 %65, label %66, label %72

66:                                               ; preds = %64
  %67 = tail call i48 @CRT_i48mulhu(i48 noundef %54, i48 noundef %50) #3
  %68 = icmp eq i48 %61, %67
  br i1 %68, label %69, label %72

69:                                               ; preds = %66
  %70 = tail call fastcc i1 @test_A_UBC_UIY_UIX() #4
  %71 = add nuw nsw i24 %41, 1
  br i1 %70, label %40, label %72, !llvm.loop !8

72:                                               ; preds = %4, %37, %66, %64, %43, %69, %40
  %73 = phi i24 [ 0, %40 ], [ 412, %43 ], [ 413, %64 ], [ 415, %66 ], [ 416, %69 ], [ 402, %4 ], [ 403, %37 ]
  ret i24 %73
}

; Function Attrs: minsize optsize
declare dso_local i48 @CRT_i48mulhu(i48 noundef, i48 noundef) local_unnamed_addr #0

; Function Attrs: minsize mustprogress nofree norecurse nosync nounwind optsize willreturn memory(read, argmem: none, inaccessiblemem: none, target_mem0: none, target_mem1: none)
declare hidden fastcc noundef i1 @test_A_UBC_UIY_UIX() unnamed_addr #2

attributes #0 = { minsize optsize "no-trapping-math"="true" "stack-protector-buffer-size"="8" }
attributes #1 = { minsize nounwind optsize "no-trapping-math"="true" "stack-protector-buffer-size"="8" }
attributes #2 = { minsize mustprogress nofree norecurse nosync nounwind optsize willreturn memory(read, argmem: none, inaccessiblemem: none, target_mem0: none, target_mem1: none) "no-trapping-math"="true" "stack-protector-buffer-size"="8" }
attributes #3 = { minsize nounwind optsize }
attributes #4 = { minsize optsize }

!llvm.ident = !{!0}
!llvm.errno.tbaa = !{!1}
!llvm.module.flags = !{!5}

!0 = !{!"clang version 22.1.8 (https://github.com/CE-Programming/llvm-project 29fcf687efada0957deba2a5adfc50c9fb7d62d3)"}
!1 = !{!2, !2, i64 0}
!2 = !{!"int", !3, i64 0}
!3 = !{!"omnipotent char", !4, i64 0}
!4 = !{!"Simple C/C++ TBAA"}
!5 = !{i32 1, !"wchar_size", i32 2}
!6 = distinct !{!6, !7}
!7 = !{!"llvm.loop.mustprogress"}
!8 = distinct !{!8, !7}
