#version 450

struct LocalLight
{
    vec4 posRange;
    vec4 dirAngle;
    vec4 rightHalfWidth;
    vec4 upHalfHeight;
    vec4 colorBrightness;
    vec4 meta;
};

layout(set = 0, binding = 0) uniform Scene
{
    mat4 viewProjection;
    mat4 lightViewProjection;
    vec4 cameraPosition;
    vec4 lightDirection;
    vec4 lightColor;
    vec4 ambientTop;
    vec4 ambientBottom;
    vec4 params;
    vec4 celestialParams;
    LocalLight localLights[8];
    mat4 localShadowVP[4];
    vec4 localShadowMeta[4];
} scene;

layout(set = 0, binding = 1) uniform Object
{
    mat4 model;
} object;

layout(set = 0, binding = 2) uniform sampler2D shadowMap;
layout(set = 0, binding = 3) uniform sampler2D localShadowDepth0;
layout(set = 0, binding = 4) uniform sampler2D localShadowDepth1;
layout(set = 0, binding = 5) uniform sampler2D localShadowDepth2;
layout(set = 0, binding = 6) uniform sampler2D localShadowDepth3;
layout(set = 0, binding = 7) uniform samplerCube localCubeDepth0;
layout(set = 0, binding = 8) uniform samplerCube localCubeDepth1;
layout(set = 0, binding = 9) uniform samplerCube localCubeDepth2;
layout(set = 0, binding = 10) uniform samplerCube localCubeDepth3;
layout(set = 1, binding = 0) uniform sampler2D tex2D;
layout(set = 1, binding = 1) uniform samplerCube texCube;

layout(push_constant) uniform Push
{
    vec4 tint;
    vec4 flags;
} push;

layout(location = 0) in vec3 vWorldPos;
layout(location = 1) in vec3 vNormal;
layout(location = 2) in vec2 vUV;
layout(location = 3) in vec4 vColor;

layout(location = 0) out vec4 outColor;

float shadowFactor(vec3 worldPos, vec3 normal)
{
    if (scene.lightDirection.w < 0.5) {
        return 1.0;
    }
    // The light view-projection already maps depth into Vulkan's 0..1
    // range on the CPU; only x/y are GL-style -1..1 and need remapping.
    // (Remapping z as well shifted every compare by half the frustum,
    // turning the sun shadow into streaky acne bands.)
    vec3 biasedPos = worldPos + normalize(normal) * scene.params.w;
    vec4 lightSpace = scene.lightViewProjection * vec4(biasedPos, 1.0);
    vec3 projected = lightSpace.xyz / lightSpace.w;
    projected.xy = projected.xy * 0.5 + 0.5;
    if (projected.x <= 0.0 || projected.x >= 1.0 || projected.y <= 0.0 ||
        projected.y >= 1.0 || projected.z <= 0.0 || projected.z >= 1.0) {
        return 1.0;
    }
    float ndl = abs(dot(normalize(normal), normalize(scene.lightDirection.xyz)));
    float bias = scene.lightColor.a + (1.0 - ndl) * 0.0008;
    int quality = int(scene.params.x + 0.5);
    if (quality <= 0) {
        return projected.z - bias > texture(shadowMap, projected.xy).r ? 0.0 : 1.0;
    }
    float stepSize = scene.params.z * (quality >= 3 ? 2.0 : 1.0);
    int radius = quality >= 3 ? 2 : 1;
    float visible = 0.0;
    float count = 0.0;
    for (int y = -radius; y <= radius; ++y) {
        for (int x = -radius; x <= radius; ++x) {
            float depth = texture(shadowMap, projected.xy + vec2(float(x), float(y)) * stepSize).r;
            visible += (projected.z - bias > depth) ? 0.0 : 1.0;
            count += 1.0;
        }
    }
    return visible / max(count, 1.0);
}

void main()
{
    vec4 texel = texture(tex2D, vUV);
    vec4 base = push.tint * texel;
    if (push.flags.y > 0.5) {
        base *= vColor;
    }
    if (push.flags.z > 0.5 && base.a < 0.5) {
        discard;
    }
    if (push.flags.x > 0.5) {
        outColor = base;
        return;
    }

    vec3 normal = normalize(vNormal);
    vec3 viewDir = normalize(scene.cameraPosition.xyz - vWorldPos);
    vec3 lightDir = normalize(scene.lightDirection.xyz);

    vec3 ambient = mix(scene.ambientBottom.rgb, scene.ambientTop.rgb, normal.y * 0.5 + 0.5);
    float sun = max(dot(normal, lightDir), 0.0) * shadowFactor(vWorldPos, normal);
    vec3 direct = scene.lightColor.rgb * sun;

    if (push.flags.w > 0.0 && sun > 0.0) {
        vec3 halfVector = normalize(lightDir + viewDir);
        direct += vec3(push.flags.w) *
                  pow(max(dot(normal, halfVector), 0.0), 32.0) * scene.lightColor.rgb * sun;
    }

    for (int i = 0; i < 8; ++i) {
        LocalLight light = scene.localLights[i];
        float range = light.posRange.w;
        if (range <= 0.0 || light.colorBrightness.w <= 0.0) {
            continue;
        }
        vec3 delta = vWorldPos - light.posRange.xyz;
        vec3 samplePoint = light.posRange.xyz;
        if (light.meta.x > 1.5) {
            vec3 local = delta;
            vec3 closest = vec3(dot(local, light.rightHalfWidth.xyz),
                                dot(local, light.upHalfHeight.xyz), 0.0);
            closest.x = clamp(closest.x, -light.rightHalfWidth.w, light.rightHalfWidth.w);
            closest.y = clamp(closest.y, -light.upHalfHeight.w, light.upHalfHeight.w);
            samplePoint += light.rightHalfWidth.xyz * closest.x + light.upHalfHeight.xyz * closest.y;
            delta = vWorldPos - samplePoint;
        }
        float distanceToLight = length(delta);
        float attenuation = clamp(1.0 - distanceToLight / range, 0.0, 1.0);
        attenuation *= attenuation;
        if (attenuation <= 0.0) {
            continue;
        }
        float cone = 1.0;
        if (light.meta.x > 0.5) {
            vec3 facing = normalize(samplePoint - vWorldPos);
            cone = smoothstep(light.dirAngle.w * 0.5, light.dirAngle.w,
                              dot(-facing, normalize(light.dirAngle.xyz)));
        }
        vec3 towardsLight = -delta / max(distanceToLight, 0.0001);
        float localShadow = 1.0;
        if (light.meta.y > 0.5) {
            int slot = int(light.meta.y - 0.5);
            float ndl = max(dot(normal, towardsLight), 0.0);
            vec3 biasedPos = vWorldPos + normal * scene.params.w * clamp(1.0 / max(ndl, 0.2), 1.0, 4.0);
            if (light.meta.z > 1.5) {
                vec3 lightDelta = biasedPos - light.posRange.xyz;
                float dist01 = length(lightDelta) / max(range, 0.001);
                float stored = 1.0;
                if (slot == 0) { stored = texture(localCubeDepth0, lightDelta).r; }
                else if (slot == 1) { stored = texture(localCubeDepth1, lightDelta).r; }
                else if (slot == 2) { stored = texture(localCubeDepth2, lightDelta).r; }
                else { stored = texture(localCubeDepth3, lightDelta).r; }
                // Stored texel is perspective depth (near=0.05, far=range);
                // convert back to linear distance before comparing.
                float storedNdc = stored * 2.0 - 1.0;
                float storedDist = (2.0 * 0.05 * range) / max(range + 0.05 - storedNdc * (range - 0.05), 0.0001);
                localShadow = dist01 <= storedDist / range + 0.01 ? 1.0 : 0.0;
            }
            else {
                vec4 lightSpace = scene.localShadowVP[slot] * vec4(biasedPos, 1.0);
                vec3 projected = lightSpace.xyz / lightSpace.w;
                vec2 uv = projected.xy * 0.5 + 0.5;
                if (all(greaterThanEqual(uv, vec2(0.0))) && all(lessThanEqual(uv, vec2(1.0))) &&
                    projected.z >= 0.0 && projected.z <= 1.0) {
                    float depth = 1.0;
                    if (slot == 0) { depth = texture(localShadowDepth0, uv).r; }
                    else if (slot == 1) { depth = texture(localShadowDepth1, uv).r; }
                    else if (slot == 2) { depth = texture(localShadowDepth2, uv).r; }
                    else { depth = texture(localShadowDepth3, uv).r; }
                    float bias = scene.lightColor.a + (1.0 - ndl) * 0.0008;
                    localShadow = projected.z - bias > depth ? 0.0 : 1.0;
                }
            }
        }
        direct += light.colorBrightness.rgb * light.colorBrightness.w * attenuation *
                  cone * max(dot(normal, towardsLight), 0.0) * localShadow;
    }

    outColor = vec4(base.rgb * (ambient + direct), base.a);
}
