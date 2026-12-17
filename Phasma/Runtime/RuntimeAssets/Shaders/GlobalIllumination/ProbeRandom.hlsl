#ifndef PE_PROBE_RANDOM_H
#define PE_PROBE_RANDOM_H
uint ProbeHash(uint x)
{
    x ^= x >> 16;
    x *= 0x7feb352du;
    x ^= x >> 15;
    x *= 0x846ca68bu;
    x ^= x >> 16;
    return x;
}

float ProbeRandom(uint seed)
{
    return float(ProbeHash(seed) >> 8) / 16777216.0;
}

#endif
