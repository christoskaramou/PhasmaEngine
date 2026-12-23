#include "../Common/Structures.hlsl"
#include "../Common/Common.hlsl"

[[vk::binding(4, 0)]] cbuffer SkyData : register(b4, space0)
{
    float4x4 inverseVP;
    float4x4 vp;
    float4x4 lightVP;
    float4 eye;
    float4 sun;
    float4 budgets;
    float4 controls;
    float4 viewDirection; // w: bit 0 parallel, bit 1 forward depth
    float4x4 previousVP;
}

[[vk::binding(1,0)]] Texture2D<float> Z : register(t1);
[[vk::binding(2,0)]] Texture2D<float4> Source : register(t2);
[[vk::binding(3,0)]] Texture2D<float4> Lookup : register(t3);

static const int2 grid = int2(192,108);
static const float cloudBase = 1000;
static const float3 beta = float3(5.8,13.5,33.1)*1e-6;
static const float3 extinction = float3(26.8,34.5,54.1)*1e-6;

float depthAtUV(float2 uv)
{
    uint w;
    uint h;
    Z.GetDimensions(w,h);
    float raw = Z.Load(int3(clamp(int2(uv * float2(w,h)), 0, int2(w,h)-1),0));
    return viewDirection.w >= 2 ? 1 - raw : raw;
}

void viewRay(float2 uv, out float3 origin, out float3 ray)
{
    float3 viewPoint = GetPosFromUV(uv,0.5,inverseVP);
    origin = eye.xyz;
    if ((uint(viewDirection.w) & 1) != 0)
    {
        ray = viewDirection.xyz;
        origin = viewPoint - ray * dot(viewPoint - eye.xyz,ray);
    }
    else
        ray = normalize(viewPoint - eye.xyz);
}

float noise(float3 p)
{
    float3 f = frac(p);
    f = f*f*(3-2*f);
    float base = dot(floor(p),float3(1,157,113));
    float4 n = base + float4(0,1,157,158);
    float4 v = lerp(frac(sin(n)*43758.5),frac(sin(n+113)*43758.5),f.z);
    float2 r = lerp(v.xz,v.yw,f.x);
    return lerp(r.x,r.y,f.y);
}

float density(float3 p)
{
    p.x += eye.w * 12;
    float n = noise(p/660)*0.72 + noise(p/210)*0.28;
    float edge = saturate(1-abs(p.y-1400)/400);
    return saturate((n+controls.z-1)*5)*edge;
}

float cloud(float3 origin, float3 ray)
{
    if (budgets.y == 0 || ray.y <= 0.001 || origin.y >= 1800)
        return 1;

    if (budgets.y == 1)
        return 1 - density(origin+ray*max(0,(1400-origin.y)/ray.y))*0.85;

    float t = max(0,(cloudBase-origin.y)/ray.y);
    float end = min(t+12000,(1800-origin.y)/ray.y);
    float stride = (end-t)/budgets.y;
    float tau = 0;
    for (int i=0; i<budgets.y && t<end && tau<6; ++i)
    {
        float d = density(origin+ray*(t+min(stride,end-t)*0.5));
        float stepSize = min(end-t,stride*(d<0.01 ? 1.6 : 1));
        tau += stepSize*d*0.006;
        t += stepSize;
    }

    return exp(-tau);
}

float visibility(float3 p)
{
    float v = 1;
    if (budgets.w > 0)
    {
        float4 clip = mul(float4(p,1),lightVP);
        float3 q = clip.xyz/clip.w;
        if (all(abs(q.xy)<1) && q.z>0 && q.z<1)
        {
            uint w;
            uint h;
            Lookup.GetDimensions(w,h);
            v = step(Lookup.Load(int3(NdcToUv(q.xy)*float2(w,h),0)).r,q.z+0.0004);
        }
    }

    return v*cloud(p,sun.xyz);
}

float3 integrate(float3 origin, float3 ray, float dist, bool sky)
{
    float mu = dot(ray,sun.xyz);
    float3 T = 1;
    float3 L = 0;
    float delta = dist/(budgets.x*budgets.x);
    float phase = 0.05968*(1+mu*mu);
    float mie = 0.0328*pow(max(0.054,1.593-1.54*mu),-1.5);
    for (int i=0; i<budgets.x; ++i)
    {
        float ds = (2*i+1)*delta;
        float t = i*i*delta+0.5*ds;
        float3 p = origin+ray*t;
        float h = max(0,p.y+t*t/12742000);
        float3 r = beta*exp(-h/8000);
        float a = 0.000021*exp(-h/1200);
        float3 sunlight = exp(-(r*8000+a*1200)/max(0.04,sun.y));
        float v = budgets.x>=10 && (!sky || t<8192) ? visibility(p) : 1;
        float3 loss = exp(-(r+a)*ds);
        L += T*(1-loss)*(r*phase+a*mie)/max(r+a,1e-10)*sunlight*v;
        T *= loss;
        if (all(T < 1e-5))
            break;
    }

    return L*15*sun.w*smoothstep(-0.08,0.06,sun.y);
}

// Seven logarithmic aerial slices and a sky view, tiled 4 x 2.
float4 scatterPS(VS_OUTPUT_Position_Uv input) : SV_Target
{
    int2 pixel = int2(input.uv*grid*int2(4,2));
    int slice = pixel.x/grid.x+4*(pixel.y/grid.y);
    bool sky = slice==7;
    float2 uv = (pixel%grid+0.5)/grid;
    float3 origin;
    float3 ray;
    viewRay(uv,origin,ray);
    float dist = sky ? 90000/max(0.24,ray.y) : 2*exp2(2*slice);
    float3 L = 0;
    if (!sky && !budgets.x && !budgets.y)
        return float4(0,0,0,1);

    if (budgets.x>1)
        L = integrate(origin,ray,dist,sky);
    else if (budgets.x==1)
        L = lerp(float3(0.66,0.76,0.88),float3(0.12,0.32,0.74),saturate(ray.y));

    float transmission = sky ? cloud(origin,ray) : 1;
    if (!sky && budgets.y>0 && sun.w)
        transmission = cloud(origin+ray*dist,sun.xyz);

    float4 result = float4(L,transmission);
    if (controls.w && budgets.x>=10 && (sky == (depthAtUV(uv)==0)))
    {
        // Pure pans preserve radial slice distance. Reject translations, cuts and atlas exits.
        if (controls.w == 2)
        {
            float4 clip = mul(float4(ray,0),previousVP);
            if (clip.w <= 0 || any(abs(clip.xy) >= clip.w))
                return result;

            float2 previousUV = NdcToUv(clip.xy / clip.w);
            pixel = pixel - pixel % grid + min(int2(previousUV * grid),grid-1);
        }

        float4 old = Source.Load(int3(pixel,0));
        if (all(abs(old-result)<0.015))
            result.rgb = lerp(result.rgb,old.rgb,0.45);
    }

    return result;
}

float4 sampleSlice(float2 uv, int slice, float z)
{
    float2 xy = uv*grid-0.5;
    float4 sum = 0;
    float total = 0;
    int2 base = int2(slice%4,slice/4)*grid;
    for (int i=0; i<4; ++i)
    {
        int2 p = clamp(int2(floor(xy))+int2(i%2,i/2),0,grid-1);
        float2 w = saturate(1-abs(xy-p));
        float neighbor = depthAtUV((p+0.5)/grid);
        float weight = w.x*w.y*step(abs(neighbor-z),z*0.06);
        sum += Lookup.Load(int3(base+p,0))*weight;
        total += weight;
    }

    if (total<0.001)
    {
        // Thin geometry may miss every atlas depth sample. Never borrow a deeper sunlit shaft.
        float4 nearest = Lookup.Load(int3(base+clamp(int2(round(xy)),0,grid-1),0));
        if (slice != 7 && budgets.w && budgets.x >= 10)
            nearest.rgb = 0;

        return nearest;
    }

    return sum/total;
}

float3 optics(float2 uv,float3 ray,float z)
{
    if (!sun.w)
        return 0;

    // The sky's own extinction reddens the setting disc, and the horizon clips it.
    float mu = saturate(dot(ray,sun.xyz));
    float3 disc = 0;
    if (z==0 && ray.y>0)
        disc = smoothstep(0.999982,0.999993,mu)*12*exp(-(beta*8000+0.0252)/max(0.04,sun.y));
    if (!budgets.z || sun.y<=0)
        return disc;

    float4 s = mul(float4(sun.xyz,0),vp);
    if (s.w<=0 || any(abs(s.xy)>s.w))
        return disc;

    float2 center = NdcToUv(s.xy/s.w);
    if (depthAtUV(center)>0)
        return disc;

    float visible = 0;
    for (int i=0; i<budgets.z; ++i)
        visible += depthAtUV(lerp(uv,center,(i+0.5)/budgets.z))==0 ? 1 : 0;

    float halo = pow(mu,55)*0.2+pow(mu,800)*0.6;
    if (budgets.z>=10)
    {
        float d = length(uv-(0.5+(0.5-center)*0.6));
        halo += exp(-abs(d-0.052)*220)*0.06;
    }

    return disc+float3(1,0.86,0.68)*halo*visible/budgets.z*sampleSlice(center,7,0).a;
}

float4 mainPS(VS_OUTPUT_Position_Uv input) : SV_Target
{
    float2 uv = input.uv;
    float z = depthAtUV(uv);
    float4 color = Source.Load(int3(input.position.xy,0));
    float3 origin;
    float3 ray;
    viewRay(uv,origin,ray);
    if (z==0)
    {
        float4 sky = sampleSlice(uv,7,z);
        if (budgets.x)
            color.rgb = sky.rgb;

        if (budgets.y)
        {
            float rim = pow(saturate(dot(ray,sun.xyz)),18);
            float3 lighting = 0.12+sun.w*saturate(sun.y+0.15)*(0.35+0.5*sky.a+rim);

            // Attenuate cloud contrast through the air below the layer. Keep sky.a for sun occlusion.
            float distanceToBase = max(0,cloudBase-origin.y)/max(ray.y,0.001);
            float3 contrast = exp(-distanceToBase*extinction);
            color.rgb = lerp(color.rgb,lighting,(1-sky.a)*contrast);
        }
    }
    else if (budgets.x || budgets.y)
    {
        float raw = viewDirection.w >= 2 ? 1 - z : z;
        float dist = length(GetPosFromUV(uv,raw,inverseVP)-origin);
        float level = clamp(log2(max(dist,2)*0.5)*0.5,0,6);
        float4 air = lerp(sampleSlice(uv,int(level),z),sampleSlice(uv,min(6,int(level)+1),z),frac(level));
        color.rgb *= lerp(0.55,1,air.a);
        if (budgets.x)
        {
            float height = max(0,origin.y+ray.y*dist*0.5);
            float tau = max(0,dist-controls.y)*controls.x*exp(-height/120);
            float3 haze = budgets.x==1 ? air.rgb : sampleSlice(uv,7,0).rgb;
            color.rgb = lerp(color.rgb,haze,1-exp(-tau));
            if (budgets.x>1)
                color.rgb = color.rgb*exp(-dist*extinction)+air.rgb*saturate(dist/2);
        }
    }

    if (budgets.x || budgets.z)
        color.rgb += optics(uv,ray,z)*(z==0 ? sampleSlice(uv,7,0).a : 1);

    return color;
}
