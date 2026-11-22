"""Compile actual DX9 lifecycle functions against recording doubles on Windows.
Not an in-game/driver reproduction. State backup/restore sections are exercised
with a synthetic draw between them; other render-path checks are source checks.
Generated files stay outside the repository in C:/Temp/chams-validate/dx9-tests.
"""
from pathlib import Path
import subprocess
import re

ROOT = Path(__file__).resolve().parents[4]
source = (ROOT / 'src/core/hooks/D3DHook.cpp').read_text(encoding='utf-8-sig')
OUT = Path('C:/Temp/chams-validate/dx9-tests')
OUT.mkdir(parents=True, exist_ok=True)


def function(signature):
    start = source.index(signature)
    brace = source.index('{', start)
    end, depth = brace + 1, 1
    while depth:
        depth += (source[end] == '{') - (source[end] == '}')
        end += 1
    return source[start:end]


reset = function('static HRESULT __stdcall Hooked_Reset(IDirect3DDevice9*')
reset_ex = function('static HRESULT __stdcall Hooked_ResetEx(IDirect3DDevice9Ex*')
render = function('static bool RenderImGuiOverlay(')
prepare = function('static bool PrepareGameDevice(')
can_render = function('static bool CanRenderOverlay(')
# The game retains ownership, pointer identity, output mutations and HRESULTs.
assert reset.count('original(device,params)') == 2  # bypass + active path
assert reset_ex.count('original(device,params,mode)') == 2
assert not re.search(r'params\s*->\s*\w+\s*=(?!=)', reset + reset_ex)
assert 'VT_RESETEX    = 132' in source
assert prepare.index('g_deviceResetPending') < prepare.index('IsActiveDevice(device)')
assert can_render.index('g_deviceResetPending') < can_render.index('TestCooperativeLevel')
assert 'g_deviceResetPending || g_resetDepth != 0' in function('static void SyncMenuCursor(')
assert 'g_deviceResetPending || g_resetDepth != 0' in function('static HRESULT __stdcall Hooked_SwapChainPresent(IDirect3DSwapChain9*')
assert 'IsBackbufferTarget(pDevice)' in can_render
assert 'GetForegroundWindow() != g_hGameWnd' in can_render
assert 'SetRenderTarget' not in render and 'SetDepthStencilSurface' not in render
assert 'D3DSBT_ALL' in render and 'pStateBlock->Capture()' in render
assert 'if (!hadScissor || !hadWorld || !hadView || !hadProj) return false;' in render
assert render.index('pStateBlock->Apply()') < render.index('SetViewport( &vpBefore )')
assert 'SetScissorRect(&scissorBefore)' in render
wnd = function('static LRESULT CALLBACK Hooked_WndProc( HWND hWnd, UINT message, WPARAM wParam, LPARAM lParam )\n{')
assert 'CallWindowProcW( g_originalWndProc, hWnd, message, wParam, lParam )' in wnd
assert 'WM_ACTIVATEAPP' in wnd and 'WM_DISPLAYCHANGE' in wnd
assert 'ChangeDisplaySettings' not in source and 'mat_setvideomode' not in source
# Diagnostic probes are read-only and remain inside the guarded game render path.
snapshot = function('static void LogAspectSnapshot(')
assert not re.search(r'->(?:Set|Create|Draw|Reset|Present)\w*\s*\(', snapshot)
assert 'GetRenderTargetData' not in snapshot and 'LockRect' not in snapshot
assert 'LogAspectSnapshot' not in wnd and '->Get' not in wnd
assert render.index('CanRenderOverlay') < render.index('LogAspectSnapshot')
assert render.index('pStateBlock->Capture()') < render.index('ImGui_ImplDX9_NewFrame()')
assert render.index('ImGui_ImplDX9_RenderDrawData') < render.index('pStateBlock->Apply()')
assert 'diagnosticPairs<32' in render and 'events.fetch_add' in wnd

prefix = r'''
#include <Windows.h>
#include <cassert>
#include <cstdio>
#include <cstring>
#include <cstdarg>
int diagnosticLogCount=0, snapshotCount=0;
char lastDiagnostic[2048]{};
bool loggedApplyFailure=false;
void FakeDiagnostic(const char* format, ...) {
    ++diagnosticLogCount;
    va_list args; va_start(args,format);
    vsnprintf(lastDiagnostic,sizeof(lastDiagnostic),format,args);
    va_end(args);
    if(strstr(lastDiagnostic,"Apply hr=0x80004005")) loggedApplyFailure=true;
}
#define DIAG_INFO(...) FakeDiagnostic(__VA_ARGS__)
ULONGLONG fakeNow=100;
ULONGLONG FakeGetTickCount64() { return fakeNow; }
#define GetTickCount64 FakeGetTickCount64
#define D3D_OK S_OK
#define D3DERR_INVALIDCALL E_INVALIDARG
#define D3DSBT_ALL 1
#define D3DTS_WORLD 0
#define D3DTS_VIEW 1
#define D3DTS_PROJECTION 2
struct D3DPRESENT_PARAMETERS {
    BOOL Windowed; UINT BackBufferWidth, BackBufferHeight, BackBufferFormat;
    UINT FullScreen_RefreshRateInHz; HWND hDeviceWindow;
};
struct D3DDISPLAYMODEEX { UINT Width, Height; };
struct D3DVIEWPORT9 { DWORD X,Y,Width,Height; float MinZ,MaxZ; };
struct D3DMATRIX { float m[16]; };
struct IDirect3DStateBlock9 {
    int captures=0, applies=0, releases=0; bool failCapture=false, failApply=false;
    HRESULT Capture() { ++captures; return failCapture ? E_FAIL : S_OK; }
    HRESULT Apply() { ++applies; return failApply ? E_FAIL : S_OK; }
    void Release() { ++releases; }
};
struct IDirect3DDevice9 {
    int calls=0, mutations=0, failQuery=-1; HRESULT cooperative=S_OK;
    bool failBlock=false;
    D3DVIEWPORT9 vp{80,20,1280,960,0.2f,0.8f};
    RECT scissor{90,30,1200,900}; D3DMATRIX matrices[3]{};
    IDirect3DStateBlock9 block;
    HRESULT TestCooperativeLevel() { ++calls; return cooperative; }
    HRESULT GetViewport(D3DVIEWPORT9* out) { ++calls; *out=vp; return failQuery==0 ? E_FAIL:S_OK; }
    HRESULT GetScissorRect(RECT* out) { ++calls; *out=scissor; return failQuery==1 ? E_FAIL:S_OK; }
    HRESULT GetTransform(int index,D3DMATRIX* out) { ++calls; *out=matrices[index]; return failQuery==index+2 ? E_FAIL:S_OK; }
    HRESULT SetViewport(const D3DVIEWPORT9* in) { ++mutations; vp=*in; return S_OK; }
    HRESULT SetScissorRect(const RECT* in) { ++mutations; scissor=*in; return S_OK; }
    HRESULT SetTransform(int index,const D3DMATRIX* in) { ++mutations; matrices[index]=*in; return S_OK; }
    HRESULT CreateStateBlock(int,IDirect3DStateBlock9** out) { ++calls; if(failBlock) return E_FAIL; *out=&block; return S_OK; }
};
using IDirect3DDevice9Ex=IDirect3DDevice9;
using Reset_t=HRESULT(__stdcall*)(IDirect3DDevice9*,D3DPRESENT_PARAMETERS*);
using ResetEx_t=HRESULT(__stdcall*)(IDirect3DDevice9Ex*,D3DPRESENT_PARAMETERS*,D3DDISPLAYMODEEX*);
constexpr int VT_RESET=16,VT_RESETEX=132;
Reset_t originalReset=nullptr; ResetEx_t originalResetEx=nullptr;
template<class Fn> Fn OriginalMethod(void*,int slot) {
    return reinterpret_cast<Fn>(slot==VT_RESET ? reinterpret_cast<void*>(originalReset):reinterpret_cast<void*>(originalResetEx));
}
bool g_deviceResetPending=false, g_logRecoveredDisplay=false;
unsigned g_resetDepth=0;
bool g_bUnloading=false, g_bImGuiInited=true;
int g_skipRenderFrames=0;
HWND g_hGameWnd=reinterpret_cast<HWND>(1);
IDirect3DDevice9* g_activeDevice=nullptr;
int invalidated=0,recreated=0,installed=0,initialized=0,activeQueries=0;
bool PrepareGameDevice(IDirect3DDevice9*);
bool IsActiveDevice(IDirect3DDevice9* d) { ++activeQueries; return d==g_activeDevice; }
void InstallHooksFromRealDevice(IDirect3DDevice9*) { ++installed; }
bool InitImGui(IDirect3DDevice9*) { ++initialized; return true; }
void InvalidateImGuiDevice() {
    ++invalidated; assert(g_deviceResetPending && g_resetDepth);
    assert(!PrepareGameDevice(g_activeDevice)); // simulate reset's synchronous message callback
}
void RecreateImGuiDevice() { assert(!g_deviceResetPending && !g_resetDepth); ++recreated; }
void InstallSwapChainPresentHook(IDirect3DDevice9*) { assert(!g_deviceResetPending && !g_resetDepth); ++installed; }
bool hasBackbuffer=true, backbufferTarget=true, minimized=false, focused=true;
bool GetBackbufferSize(IDirect3DDevice9* d,UINT& w,UINT& h) { ++d->calls; w=1920; h=1080; return hasBackbuffer; }
bool IsBackbufferTarget(IDirect3DDevice9* d) { ++d->calls; return backbufferTarget; }
HWND FakeGetForegroundWindow() { return focused ? g_hGameWnd : nullptr; }
BOOL FakeIsIconic(HWND) { return minimized; }
#define GetForegroundWindow FakeGetForegroundWindow
#define IsIconic FakeIsIconic
'''

code = prefix + '\nvoid LogAspectSnapshot(IDirect3DDevice9*,const char*) { ++snapshotCount; }\n'
code += function('static void ReportD3DResult(') + '\n'
code += function('static void LogOverlayRoundTrip(') + '\n'
code += prepare.replace('static bool PrepareGameDevice', 'bool PrepareGameDevice')
for signature in ('static bool CanRenderOverlay(', 'static void BeginDeviceReset(',
                  'static void EndDeviceReset('):
    code += '\n' + function(signature)
code += '\n' + reset + '\n' + reset_ex
# Compile the actual backup and restoration statements, not a rewritten model.
backup_start = render.index('    D3DVIEWPORT9 vpBefore')
backup_end = render.index('    ImGui_ImplDX9_NewFrame();')
restore_start = render.index('    const HRESULT applyHr=pStateBlock->Apply();')
code += '\nstatic bool StateRoundTrip(IDirect3DDevice9* pDevice) {\n'
code += render[backup_start:backup_end]
code += r'''
    pDevice->vp={0,0,1920,1080,0.0f,1.0f};
    pDevice->scissor={0,0,1920,1080};
    memset(pDevice->matrices,0x7f,sizeof(pDevice->matrices));
'''
code += render[restore_start:]
code += r'''
int resetCalls=0,exCalls=0; HRESULT resultToReturn=S_OK;
D3DPRESENT_PARAMETERS* expectedParams=nullptr;
D3DDISPLAYMODEEX* expectedMode=nullptr;
HRESULT __stdcall FakeReset(IDirect3DDevice9*,D3DPRESENT_PARAMETERS* p) {
    ++resetCalls; assert(p==expectedParams);
    if(p) p->BackBufferWidth=0; // mimic API's in/out parameter mutation
    return resultToReturn;
}
HRESULT __stdcall FakeResetEx(IDirect3DDevice9Ex*,D3DPRESENT_PARAMETERS* p,D3DDISPLAYMODEEX* m) {
    ++exCalls; assert(p==expectedParams && m==expectedMode); return resultToReturn;
}
int main() {
    IDirect3DDevice9 device,other;
    D3DPRESENT_PARAMETERS params{FALSE,1440,1080,22,144,nullptr};
    D3DDISPLAYMODEEX mode{1440,1080};
    g_activeDevice=&device; expectedParams=&params; expectedMode=&mode;
    originalReset=FakeReset; originalResetEx=FakeResetEx;
    // Failed reset: no recovery, no overlay device calls even if cooperative reports OK.
    resultToReturn=E_FAIL;
    assert(Hooked_Reset(&device,&params)==E_FAIL);
    assert(resetCalls==1 && invalidated==1 && recreated==0 && g_deviceResetPending);
    assert(params.BackBufferWidth==0 && params.BackBufferHeight==1080 && !params.Windowed);
    int calls=device.calls,active=activeQueries;
    assert(!CanRenderOverlay(&device) && device.calls==calls);
    assert(!PrepareGameDevice(&device) && activeQueries==active);
    // A retry is still a single original call, and only success resumes rendering.
    resultToReturn=S_OK;
    assert(Hooked_Reset(&device,&params)==S_OK);
    assert(resetCalls==2 && invalidated==2 && recreated==1 && !g_deviceResetPending);
    assert(CanRenderOverlay(&device));
    // ResetEx null/fullscreen mode parameters are passed through untouched.
    resultToReturn=E_INVALIDARG;
    assert(Hooked_ResetEx(&device,&params,&mode)==E_INVALIDARG);
    assert(g_deviceResetPending && mode.Width==1440 && mode.Height==1080);
    resultToReturn=S_OK; expectedMode=nullptr;
    assert(Hooked_ResetEx(&device,&params,nullptr)==S_OK);
    assert(!g_deviceResetPending && exCalls==2);
    // Nested ResetEx -> Reset: invalidate once; inner success cannot unblock an outer failure.
    int inv=invalidated,rec=recreated;
    BeginDeviceReset("ResetEx",&params); BeginDeviceReset("Reset",&params);
    assert(invalidated==inv+1 && g_resetDepth==2);
    EndDeviceReset(&device,"Reset",S_OK);
    assert(g_deviceResetPending && g_resetDepth==1 && recreated==rec);
    EndDeviceReset(&device,"ResetEx",E_FAIL);
    assert(g_deviceResetPending && !g_resetDepth && recreated==rec);
    BeginDeviceReset("Reset",&params); EndDeviceReset(&device,"Reset",S_OK);
    assert(!g_deviceResetPending);
    // Non-active and unload bypasses must not change overlay resource ownership.
    inv=invalidated; g_bUnloading=true;
    assert(Hooked_Reset(&device,&params)==S_OK && invalidated==inv);
    g_bUnloading=false;
    assert(Hooked_Reset(&other,&params)==S_OK && invalidated==inv);
    // Lost device must be rejected before backbuffer calls.
    device.cooperative=E_FAIL; calls=device.calls;
    assert(!CanRenderOverlay(&device) && device.calls==calls+1);
    device.cooperative=S_OK;
    minimized=true; assert(!CanRenderOverlay(&device)); minimized=false;
    focused=false; assert(!CanRenderOverlay(&device)); focused=true;
    hasBackbuffer=false; assert(!CanRenderOverlay(&device)); hasBackbuffer=true;
    backbufferTarget=false; assert(!CanRenderOverlay(&device)); backbufferTarget=true;
    // An inner failure does not override a successful outer reset either.
    BeginDeviceReset("ResetEx",&params); BeginDeviceReset("Reset",&params);
    EndDeviceReset(&device,"Reset",E_FAIL);
    assert(g_deviceResetPending && g_resetDepth==1);
    EndDeviceReset(&device,"ResetEx",S_OK); assert(!g_deviceResetPending);
    // Invalid/null arguments must remain the game's single original call.
    expectedParams=nullptr; resultToReturn=E_INVALIDARG;
    assert(Hooked_Reset(&device,nullptr)==E_INVALIDARG && g_deviceResetPending);
    expectedParams=&params; resultToReturn=S_OK;
    assert(Hooked_Reset(&device,&params)==S_OK && !g_deviceResetPending);
    // Letterboxed viewport, non-default depth range, scissor and transforms restore exactly.
    for(int i=0;i<3;++i) for(int j=0;j<16;++j) device.matrices[i].m[j]=float(100*i+j);
    auto vp=device.vp; auto sc=device.scissor; D3DMATRIX matrices[3];
    memcpy(matrices,device.matrices,sizeof matrices);
    g_logRecoveredDisplay=false;
    assert(StateRoundTrip(&device));
    assert(memcmp(&vp,&device.vp,sizeof vp)==0 && memcmp(&sc,&device.scissor,sizeof sc)==0);
    assert(memcmp(matrices,device.matrices,sizeof matrices)==0);
    // Every failed backup must skip the synthetic draw and make zero state mutations.
    for(int query=0;query<5;++query) {
        device.failQuery=query; int mutations=device.mutations;
        assert(!StateRoundTrip(&device) && device.mutations==mutations);
    }
    device.failQuery=-1; device.failBlock=true;
    int mutations=device.mutations;
    assert(!StateRoundTrip(&device) && device.mutations==mutations);
    device.failBlock=false; device.block.failCapture=true;
    int releases=device.block.releases;
    assert(!StateRoundTrip(&device) && device.mutations==mutations);
    assert(device.block.releases==releases+1);
    device.block.failCapture=false;
    // Sample scheduler: no per-frame snapshots; delayed normal samples at 1s/3s.
    assert(snapshotCount==2);
    assert(StateRoundTrip(&device) && snapshotCount==2);
    fakeNow=1100; assert(StateRoundTrip(&device) && snapshotCount==4);
    fakeNow=3099; assert(StateRoundTrip(&device) && snapshotCount==4);
    fakeNow=3100; assert(StateRoundTrip(&device) && snapshotCount==6);
    // Recovery schedules an immediate pair, then exactly two delayed pairs.
    g_logRecoveredDisplay=true; assert(StateRoundTrip(&device) && snapshotCount==8);
    fakeNow=4100; assert(StateRoundTrip(&device) && snapshotCount==10);
    fakeNow=6100; assert(StateRoundTrip(&device) && snapshotCount==12);
    // A failed stateblock Apply is recorded, but must not skip explicit restores.
    device.block.failApply=true;
    assert(StateRoundTrip(&device) && loggedApplyFailure);
    device.block.failApply=false;
    assert(memcmp(&vp,&device.vp,sizeof vp)==0 && memcmp(&sc,&device.scissor,sizeof sc)==0);
    assert(memcmp(matrices,device.matrices,sizeof matrices)==0);
    LogOverlayRoundTrip(&device,vp,sc,matrices[0],matrices[1],matrices[2]);
    assert(strstr(lastDiagnostic,"=1,1,1,1,1 queryHR="));
    device.failQuery=0;
    LogOverlayRoundTrip(&device,vp,sc,matrices[0],matrices[1],matrices[2]);
    assert(strstr(lastDiagnostic,"=0,1,1,1,1 queryHR="));
    device.failQuery=-1;
    // Hard session cap even under repeated focus/display notifications.
    for(int i=0;i<100;++i) { g_logRecoveredDisplay=true; assert(StateRoundTrip(&device)); }
    assert(snapshotCount==64);
    const int logsBefore=diagnosticLogCount;
    for(int i=0;i<10000;++i) ReportD3DResult("persistent-failure",E_FAIL,false);
    assert(diagnosticLogCount-logsBefore<=16);
    const int cappedLogs=diagnosticLogCount;
    ReportD3DResult("persistent-failure",E_FAIL,false);
    assert(diagnosticLogCount==cappedLogs);
    ReportD3DResult("sampled-success",S_OK,true);
    assert(diagnosticLogCount==cappedLogs+1);
    assert(memcmp(&vp,&device.vp,sizeof vp)==0 && memcmp(&sc,&device.scissor,sizeof sc)==0);
    assert(memcmp(matrices,device.matrices,sizeof matrices)==0);
    puts("PASS: production reset functions, nested/failure/retry/bypass cases; backup/restore/query failures; bounded normal/recovery/delayed diagnostics; source invariants");
}
'''
cpp = OUT / 'dx9_lifecycle.cpp'
cpp.write_text(code, encoding='utf-8')
vcvars = Path('C:/Program Files/Microsoft Visual Studio/18/Community/VC/Auxiliary/Build/vcvars64.bat')
command = f'call "{vcvars}" >nul && cl /nologo /std:c++17 /EHsc /W4 /Fo"{OUT}/dx9_lifecycle.obj" /Fe"{OUT}/dx9_lifecycle.exe" "{cpp}" user32.lib && "{OUT}/dx9_lifecycle.exe"'
result = subprocess.run(command, shell=True, cwd=OUT, capture_output=True, text=True, errors='replace')
(OUT / 'results.log').write_text(result.stdout + result.stderr, encoding='utf-8')
print(result.stdout + result.stderr)
raise SystemExit(result.returncode)
