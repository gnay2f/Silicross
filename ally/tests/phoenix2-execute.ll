; SPDX-License-Identifier: GPL-2.0-or-later
; Original synthetic AIR-shaped workload. The output is little-endian u32.
source_filename = "silicross-phoenix2-execute.ll"
target datalayout = "e-p:64:64-i64:64-n8:16:32"
target triple = "air64_v28-apple-macosx26.7.0"

define void @kernel(i32 %local, ptr addrspace(1) %buffer) {
  %index = zext i32 %local to i64
  %word = getelementptr i32, ptr addrspace(1) %buffer, i64 %index
  %old = load i32, ptr addrspace(1) %word, align 4
  %value = xor i32 %old, %local
  store i32 %value, ptr addrspace(1) %word, align 4
  ret void
}

!air.version = !{!0}
!air.language_version = !{!1}
!air.kernel = !{!2}
!0 = !{i32 2, i32 8, i32 0}
!1 = !{!"Metal", i32 4, i32 0, i32 0}
!2 = !{ptr @kernel, !3, !4}
!3 = !{}
!4 = !{!5, !6}
!5 = !{i32 0, !"air.thread_position_in_threadgroup", !"air.arg_type_name", !"uint", !"air.arg_name", !"local"}
!6 = !{i32 1, !"air.buffer", !"air.location_index", i32 7, i32 1, !"air.read_write", !"air.address_space", i32 1, !"air.arg_type_size", i32 4, !"air.arg_type_align_size", i32 4, !"air.arg_type_name", !"uint", !"air.arg_name", !"buffer"}
