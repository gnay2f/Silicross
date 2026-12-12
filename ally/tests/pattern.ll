; SPDX-License-Identifier: GPL-2.0-or-later
; Compilation oracle for the GFX1103 kernel ISA. One workgroup writes 64 words.
target triple = "amdgcn-amd-amdhsa"
declare i32 @llvm.amdgcn.workitem.id.x()
define amdgpu_kernel void @pattern(ptr addrspace(1) %base) {
entry:
  %id = call i32 @llvm.amdgcn.workitem.id.x()
  %word = getelementptr i32, ptr addrspace(1) %base, i32 %id
  %scaled = shl i32 %id, 2
  %value = add i32 %scaled, 21
  store i32 %value, ptr addrspace(1) %word, align 4
  ret void
}
