; cs_buf: buffers, threadgroup memory, a barrier and an atomic of a compiled
; kernel (AIR; written here as the test of SweetMetal's compute pipelines).
;
;     kernel void cs_buf(device uint *out [[buffer(0)]], const device uint *in [[buffer(1)]],
;         constant uint2 &k [[buffer(2)]], device atomic_uint *sum [[buffer(5)]],
;         threadgroup uint *tg [[threadgroup(0)]], uint3 gid [[thread_position_in_grid]],
;         uint l [[thread_index_in_threadgroup]], uint3 n [[threads_per_threadgroup]]) {
;         tg[l] = in[gid.x] * k.x;
;         threadgroup_barrier(mem_flags::mem_threadgroup);
;         uint v = tg[n.x - 1 - l];
;         out[gid.x] = v + k.y;
;         atomic_fetch_add_explicit(sum, v, memory_order_relaxed);
;     }
source_filename = "cs_buf"
target datalayout = "e-p:64:64:64-i1:8:8-i8:8:8-i16:16:16-i32:32:32-i64:64:64-f32:32:32-f64:64:64-v16:16:16-v24:32:32-v32:32:32-v48:64:64-v64:64:64-v96:128:128-v128:128:128-v192:256:256-v256:256:256-v512:512:512-v1024:1024:1024-n8:16:32"
target triple = "air64-apple-ios16.5.0"

declare void @air.wg.barrier(i32, i32) local_unnamed_addr
declare i32 @air.atomic.global.add.u.i32(ptr addrspace(1), i32, i32, i32, i1) local_unnamed_addr

define void @cs_buf(ptr addrspace(1) %out, ptr addrspace(1) %in, ptr addrspace(2) %k, ptr addrspace(1) %sum, ptr addrspace(3) %tg, <3 x i32> %gid, i32 %l, <3 x i32> %n) local_unnamed_addr {
  %x = extractelement <3 x i32> %gid, i64 0
  %xl = zext i32 %x to i64
  %kk = load <2 x i32>, ptr addrspace(2) %k, align 8
  %k0 = extractelement <2 x i32> %kk, i64 0
  %k1 = extractelement <2 x i32> %kk, i64 1
  %pi = getelementptr inbounds i32, ptr addrspace(1) %in, i64 %xl
  %a = load i32, ptr addrspace(1) %pi, align 4
  %b = mul i32 %a, %k0
  %ll = zext i32 %l to i64
  %pt = getelementptr inbounds i32, ptr addrspace(3) %tg, i64 %ll
  store i32 %b, ptr addrspace(3) %pt, align 4
  tail call void @air.wg.barrier(i32 2, i32 1)
  %n0 = extractelement <3 x i32> %n, i64 0
  %n1 = add i32 %n0, -1
  %m = sub i32 %n1, %l
  %ml = zext i32 %m to i64
  %pm = getelementptr inbounds i32, ptr addrspace(3) %tg, i64 %ml
  %v = load i32, ptr addrspace(3) %pm, align 4
  %w = add i32 %v, %k1
  %po = getelementptr inbounds i32, ptr addrspace(1) %out, i64 %xl
  store i32 %w, ptr addrspace(1) %po, align 4
  %o = tail call i32 @air.atomic.global.add.u.i32(ptr addrspace(1) %sum, i32 %v, i32 0, i32 2, i1 true)
  ret void
}

!air.version = !{!0}
!air.language_version = !{!1}
!air.kernel = !{!2}

!0 = !{i32 2, i32 5, i32 0}
!1 = !{!"Metal", i32 3, i32 0, i32 0}
!2 = !{ptr @cs_buf, !3, !4}
!3 = !{}
!4 = !{!5, !6, !7, !8, !9, !10, !11, !12}
!5 = !{i32 0, !"air.buffer", !"air.location_index", i32 0, i32 1, !"air.read_write", !"air.address_space", i32 1, !"air.arg_type_size", i32 4, !"air.arg_type_align_size", i32 4, !"air.arg_type_name", !"uint", !"air.arg_name", !"out"}
!6 = !{i32 1, !"air.buffer", !"air.location_index", i32 1, i32 1, !"air.read", !"air.address_space", i32 1, !"air.arg_type_size", i32 4, !"air.arg_type_align_size", i32 4, !"air.arg_type_name", !"uint", !"air.arg_name", !"in"}
!7 = !{i32 2, !"air.buffer", !"air.buffer_size", i32 8, !"air.location_index", i32 2, i32 1, !"air.read", !"air.address_space", i32 2, !"air.arg_type_size", i32 8, !"air.arg_type_align_size", i32 8, !"air.arg_type_name", !"uint2", !"air.arg_name", !"k"}
!8 = !{i32 3, !"air.buffer", !"air.location_index", i32 5, i32 1, !"air.read_write", !"air.address_space", i32 1, !"air.arg_type_size", i32 4, !"air.arg_type_align_size", i32 4, !"air.arg_type_name", !"atomic_uint", !"air.arg_name", !"sum"}
!9 = !{i32 4, !"air.buffer", !"air.location_index", i32 0, i32 1, !"air.read_write", !"air.address_space", i32 3, !"air.arg_type_size", i32 4, !"air.arg_type_align_size", i32 4, !"air.arg_type_name", !"uint", !"air.arg_name", !"tg"}
!10 = !{i32 5, !"air.thread_position_in_grid", !"air.arg_type_name", !"uint3", !"air.arg_name", !"gid"}
!11 = !{i32 6, !"air.thread_index_in_threadgroup", !"air.arg_type_name", !"uint", !"air.arg_name", !"l"}
!12 = !{i32 7, !"air.threads_per_threadgroup", !"air.arg_type_name", !"uint3", !"air.arg_name", !"n"}
