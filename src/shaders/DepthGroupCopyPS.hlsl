//
// RT64
//

// A depth group's copy (RenderTarget::beginDepthGroupCopy()): each sample the draw covers takes the input's depth at
// that sample, exactly. With MULTISAMPLING the shader runs once per sample (SV_SampleIndex).
#ifdef MULTISAMPLING
Texture2DMS<float> gInput : register(t1);
#else
Texture2D<float> gInput : register(t1);
#endif

float4 PSMain(in float4 pos : SV_Position
#ifdef MULTISAMPLING
    , in uint sampleIndex : SV_SampleIndex
#endif
    , out float resultDepth : SV_DEPTH) : SV_TARGET
{
#ifdef MULTISAMPLING
    resultDepth = gInput.Load(int2(pos.xy), sampleIndex);
#else
    resultDepth = gInput.Load(int3(pos.xy, 0));
#endif
    return 0.0f;
}
