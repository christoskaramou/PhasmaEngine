struct ReducePC
{
    float low;
    float high;
    float minEV;
    float maxEV;
    float brighten;
    float darken;
    float seconds;
    uint reset;
};
[[vk::push_constant]] ConstantBuffer<ReducePC> pc;
[[vk::binding(0, 0)]] StructuredBuffer<uint> Histogram;
[[vk::binding(1, 0)]] RWStructuredBuffer<float> Exposure;

[numthreads(1, 1, 1)]
void main()
{
    uint count = 0;
    for (uint i = 0; i < 256; ++i)
        count += Histogram[i];

    float low = count * pc.low;
    float high = count * pc.high;
    float sum = 0;
    uint prefix = 0;

    for (uint j = 0; j < 256; ++j)
    {
        uint next = prefix + Histogram[j];
        float weight = max(0.0, min(high, float(next)) - max(low, float(prefix)));
        sum += weight * (128.0 - float(j)) * 0.125;
        prefix = next;
    }

    float previous = pc.reset ? 0.0 : Exposure[0];
    float target = count ? sum / (high - low) : previous;
    target = clamp(target, pc.minEV, pc.maxEV);

    float stepEV = clamp(target - previous, -pc.darken * pc.seconds, pc.brighten * pc.seconds);
    Exposure[0] = pc.reset ? target : clamp(previous + stepEV, pc.minEV, pc.maxEV);
}
