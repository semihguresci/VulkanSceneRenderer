#pragma once

#if defined(DEFERRED_MSAA_GBUFFER)
#define DEFERRED_GBUFFER_TEXTURE(T) Texture2DMS<T>
#define DEFERRED_GBUFFER_LOAD(texture, pixel) texture.Load(int2(pixel), sampleIndex)
#define DEFERRED_GBUFFER_SAMPLE_PARAMS , uint sampleIndex
#define DEFERRED_GBUFFER_SAMPLE_ARGS , sampleIndex
#define DEFERRED_DEPTH_SAMPLE_PARAMS , uint sampleIndex, float2 sampleOffset
#define DEFERRED_DEPTH_SAMPLE_ARGS , sampleIndex, sampleOffset
#define DEFERRED_DEPTH_SAMPLE_OFFSET sampleOffset
#define DEFERRED_GBUFFER_SAMPLE_INPUT , uint sampleIndex : SV_SampleIndex
#define DEFERRED_GBUFFER_SAMPLE_OFFSET(position) frac(position)

// The screen-space contact trace still marches resolved depth and normals.
// The receiver position and its material use the original G-buffer sample.
[[vk::binding(25, 0)]] Texture2D<float> gContactDepthTexture;
[[vk::binding(26, 0)]] Texture2D<float4> gContactNormalTexture;
#else
#define DEFERRED_GBUFFER_TEXTURE(T) Texture2D<T>
#define DEFERRED_GBUFFER_LOAD(texture, pixel) texture.Load(int3(pixel, 0))
#define DEFERRED_GBUFFER_SAMPLE_PARAMS
#define DEFERRED_GBUFFER_SAMPLE_ARGS
#define DEFERRED_DEPTH_SAMPLE_PARAMS
#define DEFERRED_DEPTH_SAMPLE_ARGS
#define DEFERRED_DEPTH_SAMPLE_OFFSET 0.5.xx
#define DEFERRED_GBUFFER_SAMPLE_INPUT
#define DEFERRED_GBUFFER_SAMPLE_OFFSET(position) 0.5.xx
#define gContactDepthTexture gDepthTexture
#define gContactNormalTexture gNormalTexture
#endif
