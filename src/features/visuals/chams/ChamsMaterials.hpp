#pragma once

// ============================================================
//  ChamsMaterials.hpp — chams material factory and cache
// ============================================================

#include "sdk/SDK.hpp"

// Append-only style IDs: all saved values 0..10 retain their meaning.
// In particular, 0 is lit and 4 is unlit; Original stays at 10.
enum ChamsStyle : int
{
    CHAMS_MATERIAL    = 0,  // soft lit (half-lambert) solid color
    CHAMS_GLOW        = 1,  // additive fresnel glow, dark core
    CHAMS_METALLIC    = 2,  // tinted reflections + phong highlight
    CHAMS_WIREFRAME   = 3,
    CHAMS_FLAT        = 4,  // unlit solid color
    CHAMS_GLOSSY      = 5,  // plastic: strong white specular
    CHAMS_CHROME      = 6,  // mirror chrome tinted by the color
    CHAMS_GLASS       = 7,  // translucent body + reflective rim
    CHAMS_PEARLESCENT = 8,  // soft pastel shine
    CHAMS_GHOST       = 9,  // additive see-through
    CHAMS_ORIGINAL    = 10, // game material (use with an overlay)
    CHAMS_PULSE       = 11, // unlit emissive fill with continuous RGB breathing
    CHAMS_COUNT
};

// Overlay layer styles (drawn over the base pass)
enum ChamsOverlay : int
{
    OVERLAY_GLOW      = 0,
    OVERLAY_WIREFRAME = 1,
    OVERLAY_GHOST     = 2,
    OVERLAY_PULSE     = 3, // glow that breathes
    OVERLAY_COUNT
};

namespace ChamsMaterials
{
    // Cached by style/pass/RGBA, with a separate additive Pulse overlay.
    // Pulse uses verified draw-time material RGB modulation, never animated
    // cache keys. Creation remains rate-limited and capped at 128 per slot;
    // at the cap use the nearest cached RGBA. No guessed material-var calls.
    // Returns nullptr for CHAMS_ORIGINAL or on failure.
    SDK::IMaterial* Get( int style, bool ignorez, int r, int g, int b, int a,
                         bool pulseOverlay = false );

    // Forget every cached pointer (on unload).
    void Reset();

    // Converts HSV to RGB (0-1 range each).
    void HSVtoRGB( float h, float s, float v, float& r, float& g, float& b );
}
