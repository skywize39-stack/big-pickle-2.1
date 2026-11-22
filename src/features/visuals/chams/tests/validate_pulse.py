"""Compile production Pulse helpers against recording SDK doubles (not a game test).
Run on Windows with Python and the existing VS 18 Community C++ tools.
All generated sources/binaries/logs stay in C:/Temp/chams-validate/pulse-tests.
"""
from pathlib import Path
import re
import subprocess

ROOT = Path(__file__).resolve().parents[5]
CHAMS = ROOT / 'src/features/visuals/chams'
OUT = Path('C:/Temp/chams-validate/pulse-tests')
OUT.mkdir(parents=True, exist_ok=True)
hook = (CHAMS / 'ChamsHook.cpp').read_text(encoding='utf-8-sig')
materials = (CHAMS / 'ChamsMaterials.cpp').read_text(encoding='utf-8-sig')
header = (CHAMS / 'ChamsMaterials.hpp').read_text(encoding='utf-8-sig')


def function(text, signature):
    start = text.index(signature)
    brace = text.index('{', start)
    depth = 1
    end = brace + 1
    while depth:
        depth += (text[end] == '{') - (text[end] == '}')
        end += 1
    return text[start:end]


# Assert every existing model path forwards Pulse, not just the overlay.
assert 'if ( style == CHAMS_PULSE ) style = CHAMS_GLOW;' not in materials
assert 'PulseOpacity' not in hook and 'OverlayOpacity' not in hook
assert 'style == CHAMS_PULSE ? PulseIntensity() : 1.f' in hook
assert 'occStyle == CHAMS_PULSE ? PulseIntensity() : 1.f' in hook
assert 'vis && visStyle == CHAMS_PULSE ? PulseIntensity() : 1.f' in hook
assert hook.count('pBoneData, OverlayIntensity()') == 2
assert 'cfg.arms_style : cfg.weapon_style' in hook
assert 'cfg.local_a, cfg.local_style' in hook
assert 'CHAMS_PULSE       = 11' in header and 'OVERLAY_PULSE     = 3' in header
assert '[ CHAMS_COUNT ][ 4 ]' in materials
assert 'entry.first >> 32' in materials  # nearest-cache match includes overlay bit
assert 'mat->IsNightModeCompatible()' in hook
assert 'SetAlphaModulation( intensity' not in hook
assert 'CallVFunc' not in hook + materials  # no newly guessed engine slots
menu = (ROOT / 'src/ui/menu/Menu.cpp').read_text(encoding='utf-8-sig')
assert 'Pulse' in menu

# Inject only the clock input; execute the exact production waveform arithmetic.
pulse = function(hook, 'static float PulseIntensity()')
pulse = pulse.replace('PulseIntensity()', 'PulseIntensityAt( double seconds )')
pulse, count = re.subn(
    r'    const double seconds = std::chrono::duration<double>\(.*?\.count\(\);\n',
    '', pulse, count=1, flags=re.S)
assert count == 1

prefix = r'''
#include <Windows.h>
#include <cstdio>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <unordered_map>
#include <map>
#include <string>
#include <cassert>
namespace SDK {
struct TestKV { std::string shader; std::map<std::string,std::string> values; };
struct IMaterial {
    TestKV kv;
    float color[3] = {1,1,1};
    bool compatible = true;
    bool IsNightModeCompatible() const { return compatible; }
    void GetColorModulation(float* r,float* g,float* b) { *r=color[0]; *g=color[1]; *b=color[2]; }
    void ColorModulate(float r,float g,float b) { color[0]=r; color[1]=g; color[2]=b; }
};
void* CreateKeyValues(const char* shader) { auto* kv=new TestKV; kv->shader=shader; return kv; }
void SetKeyValueString(void* kv,const char* k,const char* v) { ((TestKV*)kv)->values[k]=v; }
void SetKeyValueInt(void* kv,const char* k,int v) { ((TestKV*)kv)->values[k]=std::to_string(v); }
bool fnKeyValues_Allocate=true, fnKeyValues_SetName=true, fnKeyValues_SetInt=true, fnKeyValues_SetString=true;
struct MaterialSystem {
    IMaterial* CreateMaterial(const char*,void* raw) {
        auto* kv=(TestKV*)raw; auto* mat=new IMaterial; mat->kv=*kv;
        sscanf_s(kv->values["$color"].c_str(),"[%f %f %f]",&mat->color[0],&mat->color[1],&mat->color[2]);
        delete kv; return mat;
    }
} materialSystem;
MaterialSystem* g_pMaterialSystem=&materialSystem;
struct StudioRender {
    IMaterial* forced=nullptr; float color[3]={1,1,1}; float alpha=1;
    void SetForcedMaterial(IMaterial* m,int,int) { forced=m; }
    void SetColorModulation(float* c) { for(int i=0;i<3;++i) color[i]=c[i]; }
    void SetAlphaModulation(float a) { alpha=a; }
} studio;
StudioRender* g_pStudioRender=&studio;
}
struct Config { struct Settings { struct Visuals { struct Chams { int overlay_style=3; } chams; } visuals; } settings; } g_config;
#define CHAMS_STAGE(n) ((void)0)
static void* s_chamsMat=nullptr;
using DrawModelExecuteFn=void(__fastcall*)(void*,void*,void*,void*,void*);
static DrawModelExecuteFn g_origDrawModelExecute=nullptr;
static bool Near(float a,float b) { return fabsf(a-b)<0.00002f; }
'''

h = header.replace('#pragma once', '').replace('#include "sdk/SDK.hpp"', '')
m = materials.replace('#include "features/visuals/chams/ChamsMaterials.hpp"', '')
helpers = '\n'.join(function(hook, s) for s in [
    'static void ResetChamsRenderState()', 'static void DrawPass(',
    'static int ClampStyle(', 'static SDK::IMaterial* OverlayMaterial('])
# Use the production group helper, with a deterministic waveform input for each test.
group = function(hook, 'static bool ApplyGroupChams(')
overlay = function(hook, 'static float OverlayIntensity()')

tests = r'''
static float testIntensity=1;
static float PulseIntensity() { return testIntensity; }
'''+overlay+'\n'+group+r'''
static bool failDraw=false;
static float observedIntensity=1;
static int calls=0;
static SDK::IMaterial* expectedMaterial=nullptr;
static void __fastcall RecordDraw(void*,void*,void*,void*,void*) {
    ++calls;
    auto& s=SDK::studio;
    assert(s.forced==expectedMaterial);
    assert(Near(s.alpha,1));
    for(int i=0;i<3;++i) {
        assert(Near(s.color[i],observedIntensity));
        if(s.forced && s.forced->compatible)
            assert(Near(s.forced->color[i],observedIntensity));
    }
    if(failDraw) RaiseException(0xE0000001,0,0,nullptr);
}
static void CheckReset(SDK::IMaterial* mat) {
    assert(SDK::studio.forced==nullptr && Near(SDK::studio.alpha,1));
    for(int i=0;i<3;++i) {
        assert(Near(SDK::studio.color[i],1));
        if(mat) assert(Near(mat->color[i],1));
    }
}
static void TestFault(SDK::IMaterial* mat) {
    bool caught=false;
    failDraw=true;
    __try { DrawPass(mat,nullptr,nullptr,nullptr,nullptr,nullptr,observedIntensity); }
    __except(EXCEPTION_EXECUTE_HANDLER) { caught=true; }
    failDraw=false;
    assert(caught); CheckReset(mat);
}
int main() {
    // More than eight cycles, including the wrap, stationary extrema and slope.
    float low=2,high=0,prev=PulseIntensityAt(0);
    for(int i=0;i<=20000;++i) {
        const double t=i*.001;
        const float value=PulseIntensityAt(t);
        assert(value>=.31999f && value<=1.00001f);
        assert(fabsf(value-prev)<.001f);
        assert(Near(value,PulseIntensityAt(t+2.4)));
        if(value<low) low=value; if(value>high) high=value; prev=value;
    }
    assert(Near(low,.32f) && Near(high,1));
    assert(Near(PulseIntensityAt(.6),.66f));
    assert(Near(PulseIntensityAt(1.2),1));
    assert(Near(PulseIntensityAt(2.4),.32f));
    auto* base=ChamsMaterials::Get(CHAMS_PULSE,false,90,180,255,255);
    auto* xray=ChamsMaterials::Get(CHAMS_PULSE,true,90,180,255,255);
    auto* ov=OverlayMaterial(OVERLAY_PULSE,90,180,255,255);
    auto* glow=ChamsMaterials::Get(CHAMS_GLOW,false,90,180,255,255);
    assert(base && xray && ov && glow);
    assert(base!=glow && base!=ov && base!=xray);
    assert(base->kv.shader=="UnlitGeneric" && ov->kv.shader=="UnlitGeneric");
    assert(glow->kv.shader=="VertexLitGeneric");
    assert(!base->kv.values.count("$translucent") && !base->kv.values.count("$additive"));
    assert(ov->kv.values["$additive"]=="1" && ov->kv.values["$translucent"]=="1");
    assert(base->kv.values["$ignorez"]=="0" && xray->kv.values["$ignorez"]=="1");
    assert(base->kv.values["$color"]=="[1.000 1.000 1.000]");
    assert(base->kv.values["$color2"]=="[0.353 0.706 1.000]");
    assert(base->kv.values["$alpha"]=="1.000");
    g_origDrawModelExecute=RecordDraw;
    for(auto* mat : {base,xray,ov}) {
        for(float v : {.32f,.66f,1.f,.66f,.32f}) {
            observedIntensity=v; expectedMaterial=mat;
            DrawPass(mat,nullptr,nullptr,nullptr,nullptr,nullptr,v);
            CheckReset(mat);
        }
    }
    observedIntensity=.32f; expectedMaterial=base;
    TestFault(base);
    base->compatible=false; // guard mismatch: existing Studio RGB fallback only
    DrawPass(base,nullptr,nullptr,nullptr,nullptr,nullptr,.32f);
    CheckReset(base); base->compatible=true;
    // Exercise the exact shared local/arms/weapon helper as well.
    observedIntensity=testIntensity=.66f; expectedMaterial=base;
    assert(ApplyGroupChams(nullptr,nullptr,nullptr,nullptr,nullptr,
                           90,180,255,255,CHAMS_PULSE,false,0,0,0,255));
    CheckReset(base);
    expectedMaterial=nullptr; observedIntensity=1;
    DrawPass(nullptr,nullptr,nullptr,nullptr,nullptr,nullptr);
    CheckReset(nullptr);
    assert(ChamsMaterials::Get(CHAMS_PULSE,false,90,180,255,255)==base);
    assert(OverlayMaterial(OVERLAY_PULSE,90,180,255,255)==ov);
    // No per-frame material allocations: only base/xray/overlay/glow slots used.
    assert(g_counter==4);
    printf("PASS: waveform 20001 samples, range %.2f..%.2f, period 2.4s\n",low,high);
    printf("PASS: production material keys/cache separation, RGB propagation at %d draws, alpha fixed, normal/SEH cleanup, compatibility fallback\n",calls);
    printf("Recording SDK doubles only: NOT runtime shader/game visual proof.\n");
}
'''
source = OUT / 'pulse_validation.cpp'
source.write_text(prefix+h+m+pulse+helpers+tests, encoding='utf-8')
vcvars = Path('C:/Program Files/Microsoft Visual Studio/18/Community/VC/Auxiliary/Build/vcvars64.bat')
command = f'call "{vcvars}" && cl /nologo /std:c++17 /EHsc /Od /Fe:pulse_validation.exe /Fo:pulse_validation.obj pulse_validation.cpp && pulse_validation.exe'
batch = OUT / 'run_validation.cmd'
batch.write_text('@echo off\n' + command + '\n', encoding='utf-8')
result = subprocess.run(str(batch), shell=True, cwd=OUT, stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
output = result.stdout.decode('utf-8', errors='replace')
(OUT / 'validation.log').write_text(output, encoding='utf-8')
print(output)
if result.returncode:
    raise SystemExit(result.returncode)
print('PASS: source coverage for visible/occluded enemies, local model, arms, weapons, and both overlay entry paths; stable enum IDs.')
