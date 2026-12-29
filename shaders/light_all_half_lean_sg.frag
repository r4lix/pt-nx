#version 460
#extension GL_KHR_shader_subgroup_basic : require
#extension GL_KHR_shader_subgroup_vote : require
#extension GL_KHR_shader_subgroup_ballot : require
#extension GL_KHR_shader_subgroup_arithmetic : require
// light_all_half_lean.frag with the light list culled per subgroup of pixels
#define PT_LIGHT_SUBGROUP 1
#define PT_LIGHT_LEAN
#include "light_half_main.glsl"
