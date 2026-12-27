// Translated shaders (GLSL + texture units) kept between launches: source/xlate_store.cpp.
#pragma once
#include <cstdint>
#include "lsw_gl_shader.h"

// LSWTCS_XLATE: 1 (default) use the store, 0 off, 2 translate anyway and compare (the check mode).
int lsw_xlate_mode();
void lsw_xlate_start(uint64_t settings);   // once, before the first get: loads the file on its own thread
bool lsw_xlate_get(uint64_t key, uint64_t ucode_hash, LswGlStage stage, LswGlShader& out);
void lsw_xlate_put(uint64_t ucode_hash, const LswGlShader& s);   // copies; written by the store's thread
