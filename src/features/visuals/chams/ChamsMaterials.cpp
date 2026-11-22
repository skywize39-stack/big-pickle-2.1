#include "features/visuals/chams/ChamsMaterials.hpp"
#include <Windows.h>
#include <cstdio>
#include <cmath>
#include <cstdint>
#include <unordered_map>

// ============================================================
//  ChamsMaterials.cpp — material factory, cache and HSV helper
// ============================================================

namespace
{
    std::unordered_map<uint64_t, SDK::IMaterial*> g_cache;
    // last material handed out per style/pass (used while rate-limited)
    // Separate visible/xray and additive-overlay slots (Pulse only).
    SDK::IMaterial* g_lastPerSlot[ CHAMS_COUNT ][ 4 ] = {};
    ULONGLONG       g_lastCreate [ CHAMS_COUNT ][ 4 ] = {};
    int             g_counter = 0;
    // Materials belong to the engine; the SDK exposes no verified release
    // operation. Bound creation instead of evicting still-live engine objects.
    constexpr int   kMaxMaterialsPerSlot = 128;
    int             g_createdPerSlot[ CHAMS_COUNT ][ 4 ] = {};

    int ClampByte( int value ) { return value < 0 ? 0 : ( value > 255 ? 255 : value ); }

    uint64_t Key( int style, bool ignorez, int r, int g, int b, int a, bool pulseOverlay )
    {
        return ( (uint64_t)style << 40 ) | ( (uint64_t)( pulseOverlay ? 1 : 0 ) << 33 ) |
               ( (uint64_t)( ignorez ? 1 : 0 ) << 32 ) |
               ( (uint64_t)( r & 255 ) << 24 ) | ( (uint64_t)( g & 255 ) << 16 ) |
               ( (uint64_t)( b & 255 ) << 8 ) | (uint64_t)( a & 255 );
    }

    void Str( void* kv, const char* k, const char* v ) { SDK::SetKeyValueString( kv, k, v ); }
    void Int( void* kv, const char* k, int v )         { SDK::SetKeyValueInt( kv, k, v ); }

    void Vec( void* kv, const char* k, float x, float y, float z )
    {
        char buf[ 64 ];
        sprintf_s( buf, "[%.3f %.3f %.3f]", x, y, z );
        SDK::SetKeyValueString( kv, k, buf );
    }

    void Flt( void* kv, const char* k, float v )
    {
        char buf[ 32 ];
        sprintf_s( buf, "%.3f", v );
        SDK::SetKeyValueString( kv, k, buf );
    }

    SDK::IMaterial* Build( int style, bool ignorez, int ir, int ig, int ib, int ia, bool pulseOverlay )
    {
        const float r = ir / 255.f, g = ig / 255.f, b = ib / 255.f, a = ia / 255.f;
        const bool unlit = style == CHAMS_FLAT || style == CHAMS_WIREFRAME ||
                           style == CHAMS_GHOST || style == CHAMS_PULSE;

        void* kv = SDK::CreateKeyValues( unlit ? "UnlitGeneric" : "VertexLitGeneric" );
        if ( !kv )
            return nullptr;

        Str( kv, "$basetexture", "vgui/white" );
        Int( kv, "$model",   1 );
        Int( kv, "$nofog",   1 );
        Int( kv, "$ignorez", ignorez ? 1 : 0 );
        Int( kv, "$nocull",  style == CHAMS_WIREFRAME ? 1 : 0 );
        // Use the shader's primary tint, not two multiplied copies of RGB.
        const bool bakedPrimaryTint = unlit && style != CHAMS_PULSE;
        Vec( kv, "$color", bakedPrimaryTint ? r : 1.f,
                            bakedPrimaryTint ? g : 1.f, bakedPrimaryTint ? b : 1.f );
        Vec( kv, "$color2", r, g, b );
        // Standalone Pulse stays opaque at full configured alpha. Only its
        // overlay variant is additive; animation never changes coverage.
        if ( ia < 255 || style == CHAMS_GLASS || style == CHAMS_GLOW ||
             pulseOverlay || style == CHAMS_GHOST )
            Int( kv, "$translucent", 1 );
        float alpha = a;

        // Phong in VertexLitGeneric needs a normal map; a flat one keeps
        // the model's own smooth normals.
        auto phong = [ & ]( float exponent, float boost, const char* fresnel )
        {
            Str( kv, "$bumpmap", "dev/flat_normal" );
            Int( kv, "$phong", 1 );
            Flt( kv, "$phongexponent", exponent );
            Flt( kv, "$phongboost", boost );
            Str( kv, "$phongfresnelranges", fresnel );
        };
        auto envmap = [ & ]( float tr, float tg, float tb )
        {
            Str( kv, "$envmap", "env_cubemap" );
            Vec( kv, "$envmaptint", tr, tg, tb );
            Int( kv, "$envmapcontrast", 1 );
            Flt( kv, "$envmapsaturation", 1.f );
        };

        switch ( style )
        {
        case CHAMS_MATERIAL:
            Int( kv, "$halflambert", 1 );
            break;

        case CHAMS_PULSE:
            // UnlitGeneric's white fill stays emissive-looking in shadow and
            // consumes IMaterial::ColorModulate directly. RGB lives in
            // $color2, so renderer writes to $color cannot erase its hue.
            // No unmodulated cubemap/phong term can hide the brightness cycle.
            if ( pulseOverlay ) Int( kv, "$additive", 1 );
            break;

        case CHAMS_GLOW:
            // Restrained additive fill, broad colored highlight and rim.
            // Uses the existing VertexLitGeneric path, not a custom shader.
            Int( kv, "$additive", 1 );
            Vec( kv, "$color2", r * 0.08f, g * 0.08f, b * 0.08f );
            envmap( r * 0.35f, g * 0.35f, b * 0.35f );
            Int( kv, "$envmapfresnel", 1 );
            phong( 6.f, 1.8f, "[0 0.35 1]" );
            Vec( kv, "$phongtint", r, g, b );
            Int( kv, "$rimlight", 1 );
            Flt( kv, "$rimlightexponent", 3.f );
            Flt( kv, "$rimlightboost", 1.6f );
            break;

        case CHAMS_METALLIC:
            // Satin: broad, subdued highlights instead of a white-hot coat.
            Int( kv, "$halflambert", 1 );
            phong( 18.f, 1.4f, "[0.15 0.45 1]" );
            Vec( kv, "$phongtint", 0.35f + r * 0.65f, 0.35f + g * 0.65f, 0.35f + b * 0.65f );
            envmap( r * 0.28f, g * 0.28f, b * 0.28f );
            Flt( kv, "$envmapcontrast", 0.25f );
            break;

        case CHAMS_WIREFRAME:
            Int( kv, "$wireframe", 1 );
            break;

        case CHAMS_FLAT:
            break;

        case CHAMS_GLOSSY:
            // Lacquer: saturated body with a tight neutral clear-coat shine.
            Int( kv, "$halflambert", 1 );
            phong( 72.f, 2.8f, "[0.12 0.4 1]" );
            Vec( kv, "$phongtint", 1.f, 1.f, 1.f );
            envmap( 0.10f, 0.10f, 0.10f );
            break;

        case CHAMS_CHROME:
            // Dark substrate and stronger neutral reflections distinguish metal.
            Vec( kv, "$color2", r * 0.18f, g * 0.18f, b * 0.18f );
            phong( 110.f, 3.2f, "[0.25 0.65 1]" );
            Vec( kv, "$phongtint", 0.9f, 0.95f, 1.f );
            envmap( 0.45f + r * 0.35f, 0.45f + g * 0.35f, 0.45f + b * 0.35f );
            Flt( kv, "$envmapsaturation", 0.3f );
            break;

        case CHAMS_GLASS:
            // Translucent crystal, no refraction shader or screen texture needed.
            alpha = a * 0.32f;
            Vec( kv, "$color2", r * 0.35f, g * 0.35f, b * 0.35f );
            phong( 96.f, 2.4f, "[0.05 0.3 1]" );
            Vec( kv, "$phongtint", 0.85f, 0.95f, 1.f );
            envmap( 0.18f + r * 0.32f, 0.18f + g * 0.32f, 0.18f + b * 0.32f );
            Int( kv, "$envmapfresnel", 1 );
            break;

        case CHAMS_PEARLESCENT:
            Int( kv, "$halflambert", 1 );
            // Pastel body plus a complementary satin sheen (not iridescence).
            Vec( kv, "$color2", 0.25f + r * 0.75f, 0.25f + g * 0.75f, 0.25f + b * 0.75f );
            phong( 14.f, 1.5f, "[0.05 0.4 1]" );
            Vec( kv, "$phongtint", 1.f - r * 0.35f, 1.f - g * 0.35f, 1.f - b * 0.35f );
            envmap( 0.12f + r * 0.12f, 0.12f + g * 0.12f, 0.12f + b * 0.12f );
            Flt( kv, "$envmapcontrast", 0.f );
            break;

        case CHAMS_GHOST:
            Int( kv, "$additive", 1 );
            alpha = a * 0.6f;
            break;
        }

        Flt( kv, "$alpha", alpha );

        char name[ 64 ];
        sprintf_s( name, "_csso_chams_%d_%d_%d", style, ignorez ? 1 : 0, ++g_counter );
        return SDK::g_pMaterialSystem->CreateMaterial( name, kv );
    }
}

void ChamsMaterials::HSVtoRGB( float h, float s, float v, float& r, float& g, float& b )
{
    int   i  = (int)( h * 6.0f );
    float f  = h * 6.0f - (float)i;
    float p  = v * ( 1.0f - s );
    float q  = v * ( 1.0f - f * s );
    float t  = v * ( 1.0f - ( 1.0f - f ) * s );
    float rr, gg, bb;
    switch ( i % 6 )
    {
    case 0: rr=v;  gg=t;  bb=p;  break;
    case 1: rr=q;  gg=v;  bb=p;  break;
    case 2: rr=p;  gg=v;  bb=t;  break;
    case 3: rr=p;  gg=q;  bb=v;  break;
    case 4: rr=t;  gg=p;  bb=v;  break;
    case 5: rr=v;  gg=p;  bb=q;  break;
    default: rr=gg=bb=0;          break;
    }
    r = rr; g = gg; b = bb;
}

SDK::IMaterial* ChamsMaterials::Get( int style, bool ignorez, int r, int g, int b, int a, bool pulseOverlay )
{
    if ( style < 0 || style >= CHAMS_COUNT || style == CHAMS_ORIGINAL )
        return nullptr;
    if ( !SDK::g_pMaterialSystem || !SDK::fnKeyValues_Allocate ||
         !SDK::fnKeyValues_SetName || !SDK::fnKeyValues_SetInt || !SDK::fnKeyValues_SetString )
        return nullptr;

    pulseOverlay = style == CHAMS_PULSE && pulseOverlay;
    const int slot = ( ignorez ? 1 : 0 ) + ( pulseOverlay ? 2 : 0 );
    r = ClampByte( r ); g = ClampByte( g ); b = ClampByte( b ); a = ClampByte( a );

    const uint64_t key = Key( style, ignorez, r, g, b, a, pulseOverlay );
    auto it = g_cache.find( key );
    if ( it != g_cache.end() )
        return g_lastPerSlot[ style ][ slot ] = it->second;

    // Rate limit: at most one new material per style/pass every 60 ms.
    const ULONGLONG now = GetTickCount64();
    SDK::IMaterial*& last = g_lastPerSlot[ style ][ slot ];
    if ( g_createdPerSlot[ style ][ slot ] >= kMaxMaterialsPerSlot )
    {
        // At the lifetime budget, approximate with the closest cached RGBA
        // instead of freezing whichever color happened to be drawn last.
        int bestDistance = 4 * 255 * 255 + 1;
        for ( const auto& entry : g_cache )
        {
            if ( ( entry.first >> 32 ) != ( key >> 32 ) ) continue;
            const int dr = r - static_cast<int>( ( entry.first >> 24 ) & 255 );
            const int dg = g - static_cast<int>( ( entry.first >> 16 ) & 255 );
            const int db = b - static_cast<int>( ( entry.first >> 8 ) & 255 );
            const int da = a - static_cast<int>( entry.first & 255 );
            const int distance = dr * dr + dg * dg + db * db + da * da;
            if ( distance < bestDistance )
            {
                bestDistance = distance;
                last = entry.second;
            }
        }
        return last;
    }
    if ( last && now - g_lastCreate[ style ][ slot ] < 60 )
        return last;

    SDK::IMaterial* mat = Build( style, ignorez, r, g, b, a, pulseOverlay );
    g_lastCreate[ style ][ slot ] = now;
    if ( mat )
    {
        g_cache[ key ] = mat;
        ++g_createdPerSlot[ style ][ slot ];
        last = mat;
    }
    return mat ? mat : last;
}

void ChamsMaterials::Reset()
{
    g_cache.clear();
    for ( auto& s : g_lastPerSlot ) for ( auto& p : s ) p = nullptr;
    for ( auto& s : g_lastCreate ) for ( auto& p : s ) p = 0;
    for ( auto& s : g_createdPerSlot ) for ( auto& p : s ) p = 0;
    // Do not delete engine-owned materials or rewind their unique name counter.
}
