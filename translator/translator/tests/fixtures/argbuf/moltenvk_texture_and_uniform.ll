; ModuleID = 'nvmtl-air'
source_filename = "textured_tint"
target datalayout = "e-p:64:64:64-i1:8:8-i8:8:8-i16:16:16-i32:32:32-i64:64:64-f32:32:32-f64:64:64-v16:16:16-v24:32:32-v32:32:32-v48:64:64-v64:64:64-v96:128:128-v128:128:128-v192:256:256-v256:256:256-v512:512:512-v1024:1024:1024-n8:16:32"
target triple = "air64_v28-apple-macosx26.7.0"

%struct.spvDescriptorSetBuffer0 = type { ptr addrspace(2), ptr addrspace(2), ptr addrspace(2), %"struct.metal::texture2d", %"struct.metal::sampler" }
%"struct.metal::texture2d" = type { ptr addrspace(1) }
%"struct.metal::sampler" = type { ptr addrspace(2) }
%struct.D = type { %"struct.metal::matrix", %"struct.metal::matrix", <4 x float>, <3 x float> }
%"struct.metal::matrix" = type { [4 x <4 x float>] }

; Function Attrs: convergent mustprogress nofree nounwind willreturn memory(read)
define <{ <4 x float> }> @textured_tint(<2 x float> %in.0, ptr addrspace(2) noundef readonly align 8 captures(none) dereferenceable(40) "air-buffer-no-alias" %spvDescriptorSet0) local_unnamed_addr #0 {
entry:
  %agg.tmp.sroa.0.0..sroa_idx = getelementptr inbounds %struct.spvDescriptorSetBuffer0, ptr addrspace(2) %spvDescriptorSet0, i64 0, i32 4, i32 0
  %agg.tmp.sroa.0.0.copyload = load ptr addrspace(2), ptr addrspace(2) %agg.tmp.sroa.0.0..sroa_idx, align 8, !tbaa.struct !27, !alias.scope !32
  %t.i = getelementptr inbounds %struct.spvDescriptorSetBuffer0, ptr addrspace(2) %spvDescriptorSet0, i64 0, i32 3, i32 0
  %0 = load ptr addrspace(1), ptr addrspace(2) %t.i, align 8, !tbaa !35, !alias.scope !32
  %1 = tail call { <4 x float>, i8 } @air.sample_texture_2d.v4f32(ptr addrspace(1) readonly captures(none) %0, ptr addrspace(2) readonly captures(none) %agg.tmp.sroa.0.0.copyload, <2 x float> %in.0, i1 true, <2 x i32> zeroinitializer, i1 false, float 0.000000e+00, float 0.000000e+00, i32 0) #2
  %2 = extractvalue { <4 x float>, i8 } %1, 0
  %m_24 = getelementptr inbounds %struct.spvDescriptorSetBuffer0, ptr addrspace(2) %spvDescriptorSet0, i64 0, i32 1
  %3 = load ptr addrspace(2), ptr addrspace(2) %m_24, align 8, !tbaa !38, !alias.scope !32
  %CM = getelementptr inbounds %struct.D, ptr addrspace(2) %3, i64 0, i32 2
  %4 = load <4 x float>, ptr addrspace(2) %CM, align 16, !tbaa !42
  %mul = fmul fast <4 x float> %4, %2
  %5 = insertvalue <{ <4 x float> }> undef, <4 x float> %mul, 0
  ret <{ <4 x float> }> %5
}

; Function Attrs: convergent mustprogress nofree nounwind willreturn memory(argmem: read)
declare { <4 x float>, i8 } @air.sample_texture_2d.v4f32(ptr addrspace(1) readonly captures(none), ptr addrspace(2) readonly captures(none), <2 x float>, i1, <2 x i32>, i1, float, float, i32) local_unnamed_addr #1

attributes #0 = { convergent mustprogress nofree nounwind willreturn memory(read) "approx-func-fp-math"="true" "frame-pointer"="all" "min-legal-vector-width"="128" "no-builtins" "no-infs-fp-math"="true" "no-nans-fp-math"="true" "no-signed-zeros-fp-math"="true" "no-trapping-math"="true" "stack-protector-buffer-size"="8" "unsafe-fp-math"="true" }
attributes #1 = { convergent mustprogress nofree nounwind willreturn memory(argmem: read) }
attributes #2 = { convergent nounwind willreturn memory(argmem: read) }

!llvm.module.flags = !{!0, !1, !2, !3, !4, !5, !6, !7}
!llvm.ident = !{!8}
!air.version = !{!9}
!air.language_version = !{!10}
!air.compile_options = !{!11, !12, !13}
!air.fragment = !{!14}

!0 = !{i32 1, !"wchar_size", i32 4}
!1 = !{i32 7, !"frame-pointer", i32 2}
!2 = !{i32 7, !"air.max_device_buffers", i32 31}
!3 = !{i32 7, !"air.max_constant_buffers", i32 31}
!4 = !{i32 7, !"air.max_threadgroup_buffers", i32 31}
!5 = !{i32 7, !"air.max_textures", i32 128}
!6 = !{i32 7, !"air.max_read_write_textures", i32 8}
!7 = !{i32 7, !"air.max_samplers", i32 16}
!8 = !{!"Apple metal version 32023.886 (metalfe-32023.886.1)"}
!9 = !{i32 2, i32 8, i32 0}
!10 = !{!"Metal", i32 4, i32 0, i32 0}
!11 = !{!"air.compile.denorms_disable"}
!12 = !{!"air.compile.fast_math_enable"}
!13 = !{!"air.compile.framebuffer_fetch_enable"}
!14 = !{ptr @textured_tint, !15, !17}
!15 = !{!16}
!16 = !{!"air.render_target", i32 0, i32 0, !"air.arg_type_name", !"float4", !"air.arg_name", !"o"}
!17 = !{!18, !19}
!18 = !{i32 0, !"air.fragment_input", !"user(locn0)", !"air.center", !"air.perspective", !"air.arg_type_name", !"float2", !"air.arg_name", !"t"}
!19 = !{i32 1, !"air.indirect_buffer", !"air.buffer_size", i32 40, !"air.location_index", i32 0, i32 1, !"air.read", !"air.address_space", i32 2, !"air.struct_type_info", !20, !"air.arg_type_size", i32 40, !"air.arg_type_align_size", i32 8, !"air.arg_type_name", !"spvDescriptorSetBuffer0", !"air.arg_name", !"spvDescriptorSet0"}
!20 = !{i32 0, i32 8, i32 0, !"void", !"_m0_pad", !"air.indirect_argument", !21, i32 8, i32 8, i32 0, !"D", !"m_24", !"air.indirect_argument", !22, i32 16, i32 8, i32 0, !"void", !"_m2_pad", !"air.indirect_argument", !24, i32 24, i32 8, i32 0, !"texture2d<float, sample>", !"S", !"air.indirect_argument", !25, i32 32, i32 8, i32 0, !"sampler", !"SSmplr", !"air.indirect_argument", !26}
!21 = !{i32 0, !"air.buffer", !"air.location_index", i32 0, i32 1, !"air.read", !"air.address_space", i32 2, !"air.arg_type_name", !"void", !"air.arg_name", !"_m0_pad"}
!22 = !{i32 1, !"air.buffer", !"air.location_index", i32 1, i32 1, !"air.read", !"air.address_space", i32 2, !"air.struct_type_info", !23, !"air.arg_type_size", i32 160, !"air.arg_type_align_size", i32 16, !"air.arg_type_name", !"D", !"air.arg_name", !"m_24"}
!23 = !{i32 0, i32 64, i32 0, !"float4x4", !"MV", i32 64, i32 64, i32 0, !"float4x4", !"TM", i32 128, i32 16, i32 0, !"float4", !"CM", i32 144, i32 16, i32 0, !"float3", !"MO"}
!24 = !{i32 2, !"air.buffer", !"air.location_index", i32 2, i32 1, !"air.read", !"air.address_space", i32 2, !"air.arg_type_name", !"void", !"air.arg_name", !"_m2_pad"}
!25 = !{i32 3, !"air.texture", !"air.location_index", i32 3, i32 1, !"air.sample", !"air.arg_type_name", !"texture2d<float, sample>", !"air.arg_name", !"S"}
!26 = !{i32 4, !"air.sampler", !"air.location_index", i32 4, i32 1, !"air.arg_type_name", !"sampler", !"air.arg_name", !"SSmplr"}
!27 = !{i64 0, i64 8, !28}
!28 = !{!29, !29, i64 0}
!29 = !{!"__metal_sampler_t", !30, i64 0}
!30 = !{!"omnipotent char", !31, i64 0}
!31 = !{!"Simple C++ TBAA"}
!32 = !{!33}
!33 = distinct !{!33, !34, !"air-alias-scope-arg(1)"}
!34 = distinct !{!34, !"air-alias-scopes(both)"}
!35 = !{!36, !37, i64 0}
!36 = !{!"_ZTSN5metal9texture2dIfLNS_6accessE0ELNS_16memory_coherenceE0EvEE", !37, i64 0}
!37 = !{!"__metal_texture_2d_t", !30, i64 0}
!38 = !{!39, !40, i64 8}
!39 = !{!"_ZTS23spvDescriptorSetBuffer0", !40, i64 0, !40, i64 8, !40, i64 16, !36, i64 24, !41, i64 32}
!40 = !{!"any pointer", !30, i64 0}
!41 = !{!"_ZTSN5metal7samplerE", !29, i64 0}
!42 = !{!30, !30, i64 0}
