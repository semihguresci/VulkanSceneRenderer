struct ForwardReflectionOutputs
{
    float4 color : SV_Target0;
    float4 normalAndDirection : SV_Target1;
    float4 specularWeightRoughness : SV_Target2;
    float4 originalSpecularLobe : SV_Target3;
    uint2 surfaceIds : SV_Target4;
};

ForwardReflectionOutputs EmptyForwardReflectionOutputs(float4 color)
{
    ForwardReflectionOutputs output = {};
    output.color = color;
    output.specularWeightRoughness.w = 1.0;
    return output;
}

float2 ForwardReflectionOctSign(float2 direction)
{
    return float2(direction.x < 0.0 ? -1.0 : 1.0, direction.y < 0.0 ? -1.0 : 1.0);
}

float2 EncodeForwardReflectionDirection(float3 direction)
{
    direction /= max(dot(abs(direction), 1.0.xxx), 1e-6);
    return direction.z >= 0.0 ? direction.xy :
        (1.0.xx - abs(direction.yx)) * ForwardReflectionOctSign(direction.xy);
}

float3 DecodeForwardReflectionDirection(float2 encoded)
{
    float3 direction = float3(encoded, 1.0 - abs(encoded.x) - abs(encoded.y));
    if (direction.z < 0.0)
        direction.xy = (1.0.xx - abs(direction.yx)) * ForwardReflectionOctSign(direction.xy);
    return normalize(direction);
}
