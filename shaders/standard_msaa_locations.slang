#pragma once

bool HasStandardMsaaSampleLocations(uint samples)
{
    return samples == 2u || samples == 4u || samples == 8u || samples == 16u;
}

float2 StandardMsaaSampleLocation(uint samples, uint index)
{
    // Vulkan's standard sample patterns relative to the upper-left pixel corner.
    // https://docs.vulkan.org/spec/latest/chapters/primsrast.html#primsrast-multisampling
    static const float2 samples2[2] = {
        float2(.75, .75), float2(.25, .25)};
    static const float2 samples4[4] = {
        float2(.375, .125), float2(.875, .375),
        float2(.125, .625), float2(.625, .875)};
    static const float2 samples8[8] = {
        float2(.5625, .3125), float2(.4375, .6875),
        float2(.8125, .5625), float2(.3125, .1875),
        float2(.1875, .8125), float2(.0625, .4375),
        float2(.6875, .9375), float2(.9375, .0625)};
    static const float2 samples16[16] = {
        float2(.5625, .5625), float2(.4375, .3125),
        float2(.3125, .625), float2(.75, .4375),
        float2(.1875, .375), float2(.625, .8125),
        float2(.8125, .6875), float2(.6875, .1875),
        float2(.375, .875), float2(.5, .0625),
        float2(.25, .125), float2(.125, .75),
        float2(0, .5), float2(.9375, .25),
        float2(.875, .9375), float2(.0625, 0)};
    if (samples == 2u) return samples2[index];
    if (samples == 4u) return samples4[index];
    if (samples == 8u) return samples8[index];
    if (samples == 16u) return samples16[index];
    return 0.5.xx;
}
