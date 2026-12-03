#version 450
#extension GL_GOOGLE_include_directive : require
// Vulkan film pass (compiled to SPIR-V at build time; the shader itself is film.glsl)
#define PM_VULKAN 1
#include "film.glsl"
