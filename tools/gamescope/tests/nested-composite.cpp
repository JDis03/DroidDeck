// Patch 0936's decision (src/Utils/NestedComposite.h): which reasons still composite a nested frame.
#include "Utils/NestedComposite.h"
#include <cassert>
#include <cstdio>
#include <cstring>

int main()
{
    using namespace gamescope;
    NestedFrameShape one{ 1, true, true };
    NestedFrameShape alpha{ 1, true, false };
    NestedFrameShape moved{ 1, false, true };
    NestedFrameShape two{ 2, true, true };
    NestedFrameShape none{ 0, false, false };

    // switch off: composite_force composites every frame, as before
    assert( NestedCompositeReasons( NestedComposite_Force, one, false ) == NestedComposite_Force );
    // switch on: one opaque full-output layer goes through
    assert( NestedCompositeReasons( NestedComposite_Force, one, true ) == 0 );
    // ... but not a layer with alpha, a moved/smaller one, two layers, or no layer
    assert( NestedCompositeReasons( NestedComposite_Force, alpha, true ) == NestedComposite_Force );
    assert( NestedCompositeReasons( NestedComposite_Force, moved, true ) == NestedComposite_Force );
    assert( NestedCompositeReasons( NestedComposite_Force, two, true ) == NestedComposite_Force );
    assert( NestedCompositeReasons( NestedComposite_Force, none, true ) == NestedComposite_Force );
    // every other reason still composites, with or without composite_force
    const uint32_t others[] = { NestedComposite_Upscaler, NestedComposite_Blur, NestedComposite_Filter, NestedComposite_ColorSlider,
                                NestedComposite_Fade, NestedComposite_Reshade, NestedComposite_Hdr, NestedComposite_Heatmap, NestedComposite_OverlayLimit };
    for ( uint32_t r : others )
    {
        assert( NestedCompositeReasons( r, one, true ) == r );
        assert( NestedCompositeReasons( r | NestedComposite_Force, one, true ) == r );
        assert( strcmp( NestedCompositeReasonName( r ), "?" ) != 0 );
    }
    // nothing to composite stays nothing
    assert( NestedCompositeReasons( 0, one, true ) == 0 && NestedCompositeReasons( 0, two, false ) == 0 );
    assert( !NestedFrameIsSingleOpaqueLayer( two ) && NestedFrameIsSingleOpaqueLayer( one ) );
    std::puts( "nested-composite: ok" );
    return 0;
}
