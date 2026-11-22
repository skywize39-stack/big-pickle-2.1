#pragma once

// ============================================================
//  ChamsHook.hpp — DrawModelExecute vtable detour
// ============================================================

// The detour function itself (called by the vtable patch).
// Reversed from engine.dll CModelRender::DrawModelExecute (VModelRender018,
// vtable[20] = engine+0x14A680): this, IClientRenderable*, DrawModelState_t*,
// ModelRenderInfo_t*, matrix3x4_t* (5th argument lives on the stack).
void __fastcall hkDrawModelExecute( void* thisptr, void* pRenderable,
                                    void* pState, void* pInfoRaw, void* pBoneData );
