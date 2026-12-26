// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// Converts a presented layer between SDR, HDR10 and scRGB. Based on Eglantine #557's
// hdr_tonemap.frag (PQ to SDR) and hdr_pq_encode.frag (SDR to PQ) by 101Leafy, with the
// luminances the game was told instead of fixed ones, and scRGB on either side.

#version 460

layout (location = 0) in vec4 posPos;

layout (location = 0) out vec4 frag_color;

layout (binding = 1) uniform sampler2D input_texture;

// 0: sRGB BT.709 (SDR), 1: PQ BT.2020 (HDR10), 2: linear BT.709 (scRGB).
layout (push_constant) uniform Params {
    uint input_encoding;
    uint output_encoding;
    float reference_white; // nits SDR white is shown at
    float peak;            // nits an SDR output rolls highlights off to
    float nits_per_unit;   // nits of linear 1.0 in a scRGB input
    uint premultiplied;    // colour is premultiplied by alpha
    uvec2 destination_size; // pixels the layer is drawn over
    vec4 source_crop;      // the sampled region: offset (xy) and size (zw), in texture coordinates
    // Picture tuning (video_core/hdr_tuning.h, Params). tune == 0: none, and everything below
    // does what it did before the tuning was added.
    uint tune;
    float tune_exposure;
    float tune_contrast;
    float tune_flare;
    float tune_highlights;
    float tune_shadows;
    float tune_saturation;
    float tune_highlight_blowout; // above 0 fades the colour of bright parts, below 0 adds to it
    float tune_dechroma;
    float tune_hue_correction;
    float tune_white_clip;        // nits that land on the peak
    float tune_sdr_boost;
};

const float PQ_M1 = 0.1593017578125;
const float PQ_M2 = 78.84375;
const float PQ_C1 = 0.8359375;
const float PQ_C2 = 18.8515625;
const float PQ_C3 = 18.6875;

const float SCRGB_NITS = 80.0;

const mat3 BT2020_TO_BT709 = mat3(
    1.6605, -0.1246, -0.0182,
   -0.5876,  1.1329, -0.1006,
   -0.0728, -0.0083,  1.1187);

const mat3 BT709_TO_BT2020 = mat3(
    0.6274, 0.0691, 0.0164,
    0.3293, 0.9195, 0.0880,
    0.0433, 0.0114, 0.8956);

vec3 PqToNits(vec3 e) {
    vec3 p = pow(clamp(e, 0.0, 1.0), vec3(1.0 / PQ_M2));
    return 10000.0 * pow(max(p - PQ_C1, 0.0) / (PQ_C2 - PQ_C3 * p), vec3(1.0 / PQ_M1));
}

vec3 NitsToPq(vec3 nits) {
    vec3 y = pow(clamp(nits / 10000.0, 0.0, 1.0), vec3(PQ_M1));
    return pow((PQ_C1 + PQ_C2 * y) / (1.0 + PQ_C3 * y), vec3(PQ_M2));
}

vec3 SrgbToLinear(vec3 c) {
    return mix(c / 12.92, pow((c + 0.055) / 1.055, vec3(2.4)), step(0.04045, c));
}

vec3 LinearToSrgb(vec3 c) {
    return mix(c * 12.92, 1.055 * pow(c, vec3(1.0 / 2.4)) - 0.055, step(0.0031308, c));
}

// ---- Picture tuning ----
// Brightness and colour controls in linear light, and a choice of tone mappers, after RenoDX
// (https://github.com/clshortfuse/renodx, MIT, Copyright (c) 2025 Carlos Lopez Jr. and the authors
// named below; licence text in LICENSES/MIT-RenoDX.txt). Every function marked "RenoDX" is ported
// from the named file and function of its src/shaders folder at commit b3ed3694, with RenoDX's
// parameter names and defaults. video_core/hdr_tuning.h has the same arithmetic for the unit
// tests: a change here needs the same change there.
//
// Units inside the stage are RenoDX's: linear BT.709, 1.0 = reference white ("game white").

const uint TUNE_BRIGHTNESS = 1u;
const uint TUNE_COLOUR = 2u;
const uint TUNE_STAGE_MASK = ~(3u << 9); // all but the gamma correction, which is in the decode

// The tone mapper choices, as Settings::HdrToneMapper numbers them.
const uint MAPPER_OFF = 0u;
const uint MAPPER_CLIP = 1u;
const uint MAPPER_ROLL_OFF = 2u;
const uint MAPPER_RENODRT = 3u;
const uint MAPPER_PSYCHOV = 4u;
const uint MAPPER_ACES = 5u;

const uint SCALING_LUMINANCE = 0u;
const uint SCALING_PER_CHANNEL = 1u;
const uint SCALING_MAX_CHANNEL = 2u;

const uint HUE_OKLAB = 0u;
const uint HUE_ICTCP = 1u;
const uint HUE_DTUCS = 2u;

const uint SPACE_BT709 = 0u;
const uint SPACE_BT2020 = 1u;
const uint SPACE_AP1 = 2u;

const float MID_GREY = 0.18;

// RenoDX color/rgb.hlsl. Written row by row: `v * M` below is the matrix times the vector.
const mat3 RDX_BT709_TO_BT2020 = mat3(
    0.627403896, 0.3292830384, 0.04331306566,
    0.06909728939, 0.9195403951, 0.01136231562,
    0.01639143883, 0.08801330783, 0.8955952532);
const mat3 RDX_BT2020_TO_BT709 = mat3(
    1.660491002, -0.5876411387, -0.07284986325,
    -0.1245504746, 1.132899897, -0.008349422594,
    -0.01815076335, -0.1005788981, 1.118729661);
const mat3 RDX_BT709_TO_AP1 = mat3(
    0.6130974024, 0.3395231462, 0.0473794514,
    0.0701937225, 0.9163538791, 0.0134523985,
    0.0206155929, 0.1095697729, 0.8698146342);
const mat3 RDX_AP1_TO_BT709 = mat3(
    1.7050509927, -0.6217921207, -0.0832588720,
    -0.1302564175, 1.1408047366, -0.0105483191,
    -0.0240033568, -0.1289689761, 1.1529723329);
const mat3 RDX_BT709_TO_XYZ = mat3(
    0.4123907993, 0.3575843394, 0.1804807884,
    0.2126390059, 0.7151686788, 0.0721923154,
    0.0193308187, 0.1191947798, 0.9505321522);
const mat3 RDX_XYZ_TO_BT709 = mat3(
    3.2409699419, -1.5373831776, -0.4986107603,
    -0.9692436363, 1.8759675015, 0.0415550574,
    0.0556300797, -0.2039769589, 1.0569715142);
const vec3 RDX_Y_BT709 = vec3(0.2126390059, 0.7151686788, 0.0721923154);
const vec3 RDX_Y_BT2020 = vec3(0.2627002120, 0.6779980715, 0.0593017165);
const vec3 RDX_Y_AP1 = vec3(0.2722287168, 0.6740817658, 0.0536895174);

// Whether the decoded colour is changed at all.
bool Tuning() {
    return (tune & TUNE_STAGE_MASK) != 0u;
}

uint TuneMapper() {
    return (tune >> 2) & 31u;
}

uint TuneScaling() {
    return (tune >> 7) & 3u;
}

uint TuneGamma() {
    return (tune >> 9) & 3u;
}

uint TuneSdrToHdr() {
    return (tune >> 11) & 3u;
}

uint TuneHueProcessor() {
    return (tune >> 13) & 3u;
}

uint TuneWorkingSpace() {
    return (tune >> 15) & 3u;
}

float TuneLuminance(vec3 c) {
    return dot(c, RDX_Y_BT709);
}

float MaxChannel(vec3 c) {
    return max(max(c.r, c.g), c.b);
}

float DivideSafe(float a, float b, float fallback) {
    return b == 0.0 ? fallback : a / b;
}

vec3 SignedCbrt(vec3 v) {
    return sign(v) * pow(abs(v), vec3(1.0 / 3.0));
}

float Quintic(float t) {
    return t * t * t * (t * (t * 6.0 - 15.0) + 10.0);
}

// RenoDX color/convert.hlsl: a working colour space from and to BT.709.
vec3 FromBt709(vec3 c, uint space) {
    if (space == SPACE_BT2020) {
        return c * RDX_BT709_TO_BT2020;
    }
    if (space == SPACE_AP1) {
        return c * RDX_BT709_TO_AP1;
    }
    return c;
}

vec3 ToBt709(vec3 c, uint space) {
    if (space == SPACE_BT2020) {
        return c * RDX_BT2020_TO_BT709;
    }
    if (space == SPACE_AP1) {
        return c * RDX_AP1_TO_BT709;
    }
    return c;
}

float LuminanceIn(vec3 c, uint space) {
    return dot(c, space == SPACE_BT2020 ? RDX_Y_BT2020 : (space == SPACE_AP1 ? RDX_Y_AP1 : RDX_Y_BT709));
}

// RenoDX color/clamp.hlsl, bt709::clamp::AP1.
vec3 ClampAp1(vec3 bt709) {
    return max(bt709 * RDX_BT709_TO_AP1, 0.0) * RDX_AP1_TO_BT709;
}

// RenoDX color/oklab.hlsl (Oklab by Bjorn Ottosson): lightness, green-red, blue-yellow.
vec3 ToOklab(vec3 c) {
    vec3 lms = SignedCbrt(vec3(dot(c, vec3(0.4122214708, 0.5363325363, 0.0514459929)),
                               dot(c, vec3(0.2119034982, 0.6806995451, 0.1073969566)),
                               dot(c, vec3(0.0883024619, 0.2817188376, 0.6299787005))));
    return vec3(dot(lms, vec3(0.2104542553, 0.7936177850, -0.0040720468)),
                dot(lms, vec3(1.9779984951, -2.4285922050, 0.4505937099)),
                dot(lms, vec3(0.0259040371, 0.7827717662, -0.8086757660)));
}

vec3 FromOklab(vec3 lab) {
    vec3 root = vec3(lab.x + 0.3963377774 * lab.y + 0.2158037573 * lab.z,
                     lab.x - 0.1055613458 * lab.y - 0.0638541728 * lab.z,
                     lab.x - 0.0894841775 * lab.y - 1.2914855480 * lab.z);
    vec3 lms = root * root * root;
    return vec3(dot(lms, vec3(4.0767416621, -3.3077115913, 0.2309699292)),
                dot(lms, vec3(-1.2684380046, 2.6097574011, -0.3413193965)),
                dot(lms, vec3(-0.0041960863, -0.7034186147, 1.7076147010)));
}

// RenoDX color/pq.hlsl with its scaling argument. Ours, the form: RenoDX's carries the root r
// of a code, which is close to 1 for anything bright, so a float loses most of 1 - r, the part
// the result depends on. This carries d = 1 - r: d = D (1 - y) / (1 + c3 y) and back
// y = (D - d) / (D + c3 d), with D = 1 - c1 = c2 - c3. The substitution is exact; log(1 - d)
// and exp(x) - 1 are short series, at most 3e-12 and 6e-14 of the value off.
const float PQ_D0 = 0.1640625;

// log(1 - d) for d from -0.009 to PQ_D0, as -2 atanh(d / (2 - d)).
vec3 RdxLog1m(vec3 d) {
    vec3 s = d / (2.0 - d);
    vec3 q = s * s;
    return -2.0 * s *
           (1.0 + q * (1.0 / 3.0 + q * (1.0 / 5.0 + q * (1.0 / 7.0 + q * (1.0 / 9.0)))));
}

// exp(x) - 1 for x from -0.18 to 0.
vec3 RdxExpm1(vec3 x) {
    return x * (1.0 + x * (1.0 / 2.0) * (1.0 + x * (1.0 / 3.0) * (1.0 + x * (1.0 / 4.0) *
           (1.0 + x * (1.0 / 5.0) * (1.0 + x * (1.0 / 6.0) * (1.0 + x * (1.0 / 7.0) *
           (1.0 + x * (1.0 / 8.0) * (1.0 + x * (1.0 / 9.0)))))))));
}

// v: not under 0.
vec3 RdxPqEncode(vec3 v, float scaling) {
    vec3 y = pow(v * (scaling / 10000.0), vec3(PQ_M1));
    vec3 d = PQ_D0 * (1.0 - y) / (1.0 + PQ_C3 * y);
    return exp(PQ_M2 * RdxLog1m(d));
}

// v: a code from 0 to 1. Under the code of black (log(c1) = -0.1792) the result is 0.
vec3 RdxPqDecode(vec3 v, float scaling) {
    vec3 x = max(log(max(v, 1e-30)) / PQ_M2, -0.18);
    vec3 d = -RdxExpm1(x);
    return pow(max(PQ_D0 - d, 0.0) / (PQ_D0 + PQ_C3 * d), vec3(1.0 / PQ_M1)) * (10000.0 / scaling);
}

// RenoDX color/ictcp.hlsl (ICtCp by Dolby), scaling 100. The four matrices are RenoDX's own
// products (Hunt-Pointer-Estevez with 4 % crosstalk; the IPT matrix rotated by 65 degrees with
// its second row scaled by 1.4), worked out once.
const mat3 RDX_BT709_TO_DOLBY_LMS = mat3(
    0.3027377353, 0.6117495665, 0.09035532439,
    0.1620859767, 0.7139109355, 0.1237074041,
    0.0392856878, 0.1400891479, 0.8122365101);
const mat3 RDX_DOLBY_LMS_TO_BT709 = mat3(
    6.097747624, -5.248918041, 0.1211051942,
    -1.374399251, 2.626965223, -0.247207255,
    -0.05788435854, -0.1992054805, 1.267947624);
const mat3 RDX_PLMS_TO_ICTCP = mat3(
    0.5, 0.5, 0.0,
    1.613699924, -3.323396061, 1.709696137,
    4.378062463, -4.245539832, -0.1325226311);
const mat3 RDX_ICTCP_TO_PLMS = mat3(
    1.0, 0.008606474169, 0.1110335308,
    1.0, -0.008606474169, -0.1110335308,
    1.0, 0.5600463089, -0.3206319458);

vec3 ToIctcp(vec3 c) {
    return RdxPqEncode(max(c * RDX_BT709_TO_DOLBY_LMS, 0.0), 100.0) * RDX_PLMS_TO_ICTCP;
}

vec3 FromIctcp(vec3 ictcp) {
    // Ours: held inside PQ's own range. Above 1 its decode has a pole (at 1.992) and a negative
    // base behind it.
    return RdxPqDecode(clamp(ictcp * RDX_ICTCP_TO_PLMS, 0.0, 1.0), 100.0) * RDX_DOLBY_LMS_TO_BT709;
}

// RenoDX color/dtucs.hlsl: darktable UCS (darktable Uniform Color Space), Copyright 2022
// Aurelien Pierre / darktable project,
// https://eng.aurelienpierre.com/2022/02/color-saturation-control-for-the-21th-century/, MIT.
// uvY::from::BT709 and bt709::from::dtucs::uvY, here as (Y, u, v) the way RenoDRT uses it.
const mat3 DT_XY_TO_UVD = mat3(
    -0.783941002840055, 0.277512987809202, 0.153836578598858,
    0.745273540913283, -0.205375866083878, -0.165478376301988,
    0.318707282433486, 2.16743692732158, 0.291320554395942);
const mat3 DT_UV_TO_XYD = mat3(
    0.167171472114775, 0.141299802443708, -0.00801531300850582,
    -0.150959086409163, -0.155185060382272, -0.00843312433578007,
    0.940254742367256, 1.0, -0.0256325967652889);
const float DT_L_WHITE = 0.98805049351;

vec3 ToDtucs(vec3 bt709) {
    vec3 xyz = bt709 * RDX_BT709_TO_XYZ;
    float total = xyz.x + xyz.y + xyz.z;
    if (xyz.y == 0.0 || total == 0.0) {
        return vec3(0.0);
    }
    vec3 uvd = vec3(xyz.x / total, xyz.y / total, 1.0) * DT_XY_TO_UVD;
    // Ours: a colour far outside the visible range can put the homogeneous divisor at 0; it has
    // no place in this colour model and counts as having no colour.
    if (abs(uvd.z) < 1e-6) {
        return vec3(xyz.y, 0.0, 0.0);
    }
    vec2 uv = uvd.xy / uvd.z;
    vec2 star = vec2(1.39656225667, 1.4513954287) * uv / (abs(uv) + vec2(1.49217352929, 1.52488637914));
    return vec3(xyz.y, -1.124983854323892 * star.x - 0.980483721769325 * star.y,
                1.86323315098672 * star.x + 1.971853092390862 * star.y);
}

vec3 FromDtucs(vec3 yuv) {
    vec2 star = vec2(-5.037522385190711 * yuv.y - 2.504856328185843 * yuv.z,
                     4.760029407436461 * yuv.y + 2.874012963239247 * yuv.z);
    // Ours: the two divisors are held away from 0 (they reach it only outside the colour model).
    vec2 uv = vec2(-1.49217352929, -1.52488637914) * star /
              min(abs(star) - vec2(1.39656225667, 1.4513954287), vec2(-1e-6));
    vec3 xyd = vec3(uv, 1.0) * DT_UV_TO_XYD;
    float x = DivideSafe(xyd.x, xyd.z, 0.0);
    float y = DivideSafe(xyd.y, xyd.z, 0.0);
    if (y == 0.0) {
        return vec3(0.0);
    }
    return vec3(x * yuv.x / y, yuv.x, (1.0 - x - y) * yuv.x / y) * RDX_XYZ_TO_BT709;
}

// A colour as lightness and two colour axes in the chosen hue processor, and back.
vec3 ToPerceptual(vec3 c, uint processor) {
    if (processor == HUE_ICTCP) {
        return ToIctcp(c);
    }
    if (processor == HUE_DTUCS) {
        return ToDtucs(c);
    }
    return ToOklab(c);
}

vec3 FromPerceptual(vec3 p, uint processor) {
    if (processor == HUE_ICTCP) {
        return FromIctcp(p);
    }
    if (processor == HUE_DTUCS) {
        return FromDtucs(p);
    }
    return FromOklab(p);
}

// Whether a colour of the hue processor's model lies where the model can be turned back into
// a colour, and that colour inside BT.2020, the widest range an output holds (to a thousandth of
// its largest channel, the float error of the models' round trips).
bool PerceptualInRange(vec3 p, uint processor, out vec3 bt709) {
    bt709 = vec3(0.0);
    if (processor == HUE_DTUCS) {
        // The steps of FromDtucs: both divisors and the reconstructed y must stay on their side.
        // The homogeneous divisor xyd.z is negative for every real colour (-0.026 for a grey).
        vec2 star = vec2(-5.037522385190711 * p.y - 2.504856328185843 * p.z,
                         4.760029407436461 * p.y + 2.874012963239247 * p.z);
        if (any(greaterThanEqual(abs(star), 0.98 * vec2(1.39656225667, 1.4513954287)))) {
            return false;
        }
        vec2 uv = vec2(-1.49217352929, -1.52488637914) * star / (abs(star) - vec2(1.39656225667, 1.4513954287));
        vec3 xyd = vec3(uv, 1.0) * DT_UV_TO_XYD;
        if (xyd.z > -1e-3 || xyd.y > 1e-3 * xyd.z) {
            return false;
        }
    } else if (processor == HUE_ICTCP) {
        vec3 plms = p * RDX_ICTCP_TO_PLMS;
        if (any(lessThan(plms, vec3(0.0))) || any(greaterThan(plms, vec3(1.0)))) {
            return false;
        }
    }
    bt709 = FromPerceptual(p, processor);
    vec3 wide = bt709 * RDX_BT709_TO_BT2020;
    return min(min(wide.r, wide.g), wide.b) >= -1e-3 * MaxChannel(abs(wide));
}

// A colour of the hue processor's model back as a colour. Ours: when it lies outside the model's
// own domain or outside BT.2020, its two colour axes are shortened towards the grey of the same
// lightness until it is inside (24 halvings). Every hue or saturation change comes back through
// here, so a strong setting ends at the edge of what can be shown and never beyond the model,
// where darktable UCS turns a blue into a yellow and a red into white.
vec3 FromPerceptualSafe(vec3 p, uint processor) {
    vec3 result;
    if (PerceptualInRange(p, processor, result)) {
        return result;
    }
    float low = 0.0;
    float high = 1.0;
    for (int i = 0; i < 24; ++i) {
        float middle = 0.5 * (low + high);
        if (PerceptualInRange(vec3(p.x, p.yz * middle), processor, result)) {
            low = middle;
        } else {
            high = middle;
        }
    }
    return FromPerceptual(vec3(p.x, p.yz * low), processor);
}

// The two colour axes of a colour in the hue processor's model scaled by k, as RenoDX does it,
// and back through the guard above.
vec3 ScaleChroma(vec3 p, float k, uint processor) {
    return FromPerceptualSafe(vec3(p.x, p.yz * k), processor);
}

// RenoDX colorcorrect.hlsl and reno_drt.hlsl: the colour axes blended towards another colour's,
// with the length they had.
vec2 BlendKeepLength(vec2 incorrect, vec2 correct, float strength) {
    float before = length(incorrect);
    vec2 blended = mix(incorrect, correct, strength);
    return blended * DivideSafe(before, length(blended), 1.0);
}

// RenoDX colorcorrect.hlsl, renodx::color::correct::Hue (HueOKLab, HueICtCp, HuedtUCS): the hue
// of `correct` on `incorrect`, by `strength`, in the chosen hue processor.
vec3 CorrectHue(vec3 incorrect, vec3 correct, float strength, uint processor) {
    if (strength == 0.0) {
        return incorrect;
    }
    if (processor == HUE_DTUCS) {
        vec3 a = ToDtucs(incorrect);
        vec3 b = ToDtucs(correct);
        float len_a = length(a.yz);
        float len_b = length(b.yz);
        if (len_a == 0.0 || len_b == 0.0) {
            return incorrect;
        }
        float hat_a = pow(max(a.x, 0.0), 0.631651345306265);
        float l_a = 2.098883786377 * hat_a / (hat_a + 1.12426773749357);
        float hat_b = pow(max(b.x, 0.0), 0.631651345306265);
        float l_b = 2.098883786377 * hat_b / (hat_b + 1.12426773749357);
        float c_a = 15.932993652962535 * pow(l_a, 0.6523997524738018) *
                    pow(len_a * len_a, 0.6007557017508491) / DT_L_WHITE;
        float c_b = 15.932993652962535 * pow(l_b, 0.6523997524738018) *
                    pow(len_b * len_b, 0.6007557017508491) / DT_L_WHITE;
        vec2 blended = BlendKeepLength(c_a * a.yz / len_a, c_b * b.yz / len_b, strength);
        // Ours: with no lightness (a colour whose negative channels outweigh the others) both
        // vectors are 0 and there is no angle to take.
        if (blended == vec2(0.0)) {
            return incorrect;
        }
        float h = atan(blended.y, blended.x);
        // bt709::from::dtucs::JCH with J = l_a / L_WHITE and C = c_a.
        float m = l_a > 0.0 ? pow(c_a * DT_L_WHITE / (15.932993652962535 * pow(l_a, 0.6523997524738018)),
                                  0.8322850678616855)
                            : 0.0;
        float y = pow(-1.12426773749357 * l_a / (l_a - 2.098883786377), 1.5831518565279648);
        return ClampAp1(FromPerceptualSafe(vec3(y, m * cos(h), m * sin(h)), HUE_DTUCS));
    }
    vec3 a = ToPerceptual(incorrect, processor);
    vec3 b = ToPerceptual(correct, processor);
    a.yz = BlendKeepLength(a.yz, b.yz, strength);
    return ClampAp1(FromPerceptualSafe(a, processor));
}

// RenoDX colorgrade.hlsl, renodx::color::grade::Highlights, version 4: above mid-grey, full
// strength from reference white up.
float GradeHighlights(float x, float highlights, float mid_grey) {
    if (highlights == 1.0 || x <= mid_grey) {
        return x;
    }
    float t = Quintic(clamp(log2(x / mid_grey) / log2(1.0 / mid_grey), 0.0, 1.0));
    float power = highlights > 1.0 ? highlights : 2.0 - highlights;
    float mixed = mix(x, mid_grey * pow(x / mid_grey, power), t);
    if (highlights > 1.0) {
        return mixed;
    }
    return mixed != 0.0 ? x * x / mixed : x;
}

// RenoDX colorgrade.hlsl, renodx::color::grade::Shadows, version 4: below mid-grey, full
// strength from four stops under it. Ours: lowering stops at black, and the change is written as
// mid^3 * (ratio^(2 - power) - ratio) * t, which is RenoDX's x * (x * mid / ratio^power - mid^2)
// without the division (in float the divisor rounds to 0 for a value near 1e-33).
float GradeShadows(float x, float shadows, float mid_grey) {
    if (shadows == 1.0 || x <= 0.0 || x >= mid_grey) {
        return x;
    }
    float ratio = x / mid_grey;
    float t = 1.0;
    if (x > mid_grey / 16.0) {
        t = clamp(log2(ratio) / log2(1.0 / 16.0), 0.0, 1.0);
    }
    t = Quintic(t);
    float exponent = 2.0 - (shadows > 1.0 ? shadows : 2.0 - shadows);
    float powered = exponent == 0.0 ? 1.0 : pow(ratio, exponent);
    float delta = mid_grey * mid_grey * mid_grey * (powered - ratio) * t;
    return shadows > 1.0 ? x + delta : max(x - delta, 0.0);
}

// RenoDX colorgrade.hlsl, renodx::color::grade::Contrast.
float GradeContrast(float x, float contrast, float mid_grey) {
    return x > 0.0 ? pow(x / mid_grey, contrast) * mid_grey : 0.0;
}

// RenoDX reno_drt.hlsl (the contrast and flare step of renodrt::BT709): contrast around
// mid-grey; flare raises the exponent below mid-grey and leaves it alone above. Ours: the raise
// stops at 64 times.
float TuneContrast(float y) {
    if (tune_contrast == 1.0 && tune_flare == 0.0) {
        return y;
    }
    float n = y / MID_GREY;
    // (n + flare) / n is 64 or more exactly when n <= flare / 63; asked that way a very small n
    // is never divided by.
    float raise = tune_flare > 0.0 && n <= tune_flare / 63.0 ? 64.0 : (n + tune_flare) / n;
    float computed_flare = mix(min(raise, 64.0), 1.0, clamp(n, 0.0, 1.0));
    return MID_GREY * pow(n, tune_contrast * computed_flare);
}

// Exposure, then contrast, highlights and shadows on the brightness; the colour is scaled with
// it, so hue and saturation stay.
vec3 TuneBrightness(vec3 c) {
    c *= tune_exposure;
    float y = TuneLuminance(c);
    if (y > 0.0) {
        float graded = GradeShadows(GradeHighlights(TuneContrast(y), tune_highlights, MID_GREY),
                                    tune_shadows, MID_GREY);
        c *= graded / y;
    }
    return c;
}

// RenoDX reno_drt.hlsl and colorgrade.hlsl: the blowout factor ("dechroma") and the highlight
// saturation factor ("blowout") for a brightness, then saturation.
float ChromaScale(float y) {
    float k = tune_saturation;
    if (tune_dechroma != 0.0) {
        float e = 1.0 - tune_dechroma;
        k *= 1.0 - (e > 0.0 ? clamp(pow(max(y, 0.0) / 100.0, e), 0.0, 1.0) : 1.0);
    }
    if (tune_highlight_blowout != 0.0) {
        float change = pow(1.0 - clamp(y / 100.0, 0.0, 1.0), 100.0 * abs(tune_highlight_blowout));
        k *= tune_highlight_blowout < 0.0 ? 2.0 - change : change;
    }
    return k;
}

// Saturation, highlight saturation and blowout: the two colour axes of Oklab scaled, lightness
// and hue kept, back through the guard (inside BT.2020).
vec3 TuneColour(vec3 c) {
    return ScaleChroma(ToOklab(c), ChromaScale(TuneLuminance(c)), HUE_OKLAB);
}

// ---- The curves. x in units of reference white. ----

// RenoDX tonemap/neutwo.hlsl, inverse::Neutwo(x, peak, clip) for peak 1: takes 0..1 to 0..clip.
// Ours: the same value written as clip * x / sqrt(clip^2 * (1 - x^2) + x^2); RenoDX's
// clip^2 - x^2 * (clip^2 - 1) rounds clip^2 - 1 to clip^2 in float for a large clip and then
// divides by the root of 0 at x = 1.
float RdxInverseNeutwoUnit(float x, float clip) {
    float cc = clip * clip;
    float xx = x * x;
    return clip * x * inversesqrt(max(cc * (1.0 - xx) + xx, 1e-30));
}

// RenoDX tonemap/daniele.hlsl, ToneMap, as RenoDRT sets it up (reference 100 nits, no grey
// change). Ours: 0 at and below 0 (RenoDX divides 0 by 0 there when the toe is 0).
float RdxDaniele(float x, float n, float g, float c, float c_d, float t_1) {
    if (x <= 0.0) {
        return 0.0;
    }
    const float n_r = 100.0;
    float m_0 = n / n_r;
    float m_1 = 0.5 * (m_0 + sqrt(m_0 * (m_0 + 4.0 * t_1)));
    float r_hit = 128.0 + (256.0 - 128.0) * (log(m_0) / log(10000.0 / 100.0));
    float u = pow((r_hit / m_1) / ((r_hit / m_1) + 1.0), g);
    float m = m_1 / u;
    float c_t = c_d / n_r;
    float g_ip = 0.5 * (c_t + sqrt(c_t * (c_t + 4.0 * t_1)));
    float g_ipp2 = -m_1 * pow(g_ip / m, 1.0 / g) / (pow(g_ip / m, 1.0 / g) - 1.0);
    float w_2 = c / g_ipp2;
    float s_2 = w_2 * m_1;
    float u_2 = pow((r_hit / m_1) / ((r_hit / m_1) + w_2), g);
    float m_2 = m_1 / u_2;
    float ts = pow(x / (x + s_2), g) * m_2;
    // Ours: with no toe the value is ts itself; ts * ts / (ts + 0) is 0 / 0 for a ts that
    // rounds to 0.
    return t_1 == 0.0 ? max(0.0, ts) : max(0.0, ts * ts / (ts + t_1));
}

// ---- PsychoV 35 ----
// RenoDX tonemap/psychov/test35.hlsl (Copyright (C) 2026 Carlos Lopez, MIT): psychotm_test35 with
// the options RenoDX's own Ocarina of Time mod calls it with (src/games/zelda-oot-oz,
// scene_tonemap.slangi): no human-gamut conditioning, no gamut fill, fit mode 2 ("A exact"), fit
// power 0, compression 1, target BT.2020. An observer model, not a curve: the colour goes to
// cone signals, each cone type gets a saturating response around an adaptation grey, and the
// result is fitted into the target's range. RenoDX marks this version experimental.
// The three matrices are RenoDX's products of its Stockman LMS matrix with BT.709 and BT.2020.
const mat3 P35_BT709_TO_LMS = mat3(
    0.2896057766, 0.6972466442, 0.07637127862,
    0.09018375762, 0.7073490257, 0.1122031464,
    0.01552874012, 0.05360930731, 0.5097978305);
const mat3 P35_LMS_TO_BT709 = mat3(
    4.96761965, -4.922379529, 0.3391991812,
    -0.6196828788, 2.051750652, -0.3587439844,
    -0.08615200402, -0.065819383, 1.988954483);
const mat3 P35_LMS_TO_BT2020 = mat3(
    2.908921354, -2.415564245, 0.1808342948,
    -0.227553273, 1.545796661, -0.2838427127,
    -0.05027123211, 0.04094895167, 1.755283912);
const vec3 P35_YF_WEIGHTS = vec3(0.68990272, 0.34832189, 0.0);
const vec3 P35_D65_WHITE_LMS = vec3(1.063223699, 0.9097359297, 0.5789358779);

// test35.hlsl, psycho35_Mean.
float P35Mean(vec3 v) {
    return v.x + ((v.y - v.x) + (v.z - v.x)) / 3.0;
}

// test35.hlsl, psycho35_TargetResidual.
vec3 P35TargetResidual(vec3 normalized_lms, bool wide) {
    vec3 physical = normalized_lms * P35_D65_WHITE_LMS;
    return wide ? physical * P35_LMS_TO_BT2020 : physical * P35_LMS_TO_BT709;
}

// test35.hlsl, psycho35_ResponseLogs for compression 1. There its three forms of the deficit
// are one number, the logarithm of the logistic tail, which is used directly (ours: in float
// RenoDX's middle forms round 1 + exp(-18) to 1 and take the logarithm of 0).
void P35ResponseLogs(float log_q, float k, float n, out float log_u, out float log_deficit) {
    float latent = log(k) - log(1.0 - k) + n * log_q;
    float correction = log(1.0 + exp(-abs(latent)));
    log_u = min(latent, 0.0) - correction;
    log_deficit = -max(latent, 0.0) - correction;
}

// test35.hlsl, psychotm_test35 with psycho35_ReferenceAt. Exposure moves the output grey, as
// the Ocarina mod does it; saturation is its purity scale.
vec3 PsychoV35(vec3 bt709, float peak_value) {
    const float compression = 1.0;
    // Ours: a negative cone signal counts as 0. test35.hlsl takes the logarithm of every cone
    // signal and says itself that a negative one fails there. A colour whose three cone signals
    // are positive, the wide ones of BT.2020 included, is not touched.
    vec3 input_lms = max(bt709 * P35_BT709_TO_LMS, 0.0);
    vec3 anchor_in = vec3(MID_GREY) * P35_BT709_TO_LMS;
    vec3 anchor_out = anchor_in * tune_exposure;
    if (tune_highlights != 1.0 || tune_shadows != 1.0) {
        float input_yf = dot(P35_YF_WEIGHTS, input_lms);
        float anchor_yf = dot(P35_YF_WEIGHTS, anchor_in);
        float graded_y = input_yf;
        if (tune_highlights != 1.0 && graded_y > 0.0) {
            float ratio = graded_y / anchor_yf;
            float blend = graded_y > anchor_yf ? clamp(log2(ratio) / log2(1.0 / anchor_yf), 0.0, 1.0) : 0.0;
            blend = Quintic(blend);
            float shaped = pow(ratio, abs(tune_highlights - 1.0));
            graded_y = tune_highlights > 1.0 ? graded_y * mix(1.0, shaped, blend)
                                             : graded_y / mix(1.0, shaped, blend);
        }
        if (tune_shadows != 1.0 && graded_y > 0.0) {
            float ratio = graded_y / anchor_yf;
            float blend = graded_y > anchor_yf * exp2(-4.0) ? clamp(log2(ratio) / -4.0, 0.0, 1.0) : 1.0;
            blend = Quintic(blend);
            float y2 = anchor_yf * anchor_yf;
            float target_y = tune_shadows > 1.0
                                 ? graded_y * (1.0 - y2) + y2 * anchor_yf * pow(ratio, 2.0 - tune_shadows)
                                 : graded_y * (1.0 + y2) - y2 * anchor_yf * pow(ratio, tune_shadows);
            // Ours: lowering stops at black (with the control near 0 the formula goes under 0
            // close to black, and a negative cone signal has no logarithm).
            graded_y = max(mix(graded_y, target_y, blend), 0.0);
        }
        if (input_yf != 0.0) {
            input_lms *= graded_y / input_yf;
        }
    }
    vec3 source_ratio = input_lms / anchor_in;
    if (tune_saturation != tune_contrast) {
        float neutral_ratio = dot(P35_YF_WEIGHTS, input_lms) / dot(P35_YF_WEIGHTS, anchor_in);
        vec3 purity_direction = source_ratio - neutral_ratio;
        float purity_amount = tune_saturation / tune_contrast;
        if (all(greaterThanEqual(source_ratio, vec3(0.0))) && neutral_ratio > 0.0 && purity_amount > 1.0) {
            for (int cone = 0; cone < 3; ++cone) {
                if (purity_direction[cone] < 0.0) {
                    purity_amount = min(purity_amount, neutral_ratio / -purity_direction[cone]);
                }
            }
            source_ratio = max(neutral_ratio + purity_amount * purity_direction, 0.0);
        } else {
            source_ratio = neutral_ratio + purity_amount * purity_direction;
        }
    }
    // Ours: nothing under 0 goes on to the logarithms.
    source_ratio = max(source_ratio, 0.0);
    vec3 anchor_power = pow(anchor_out / (P35_D65_WHITE_LMS * peak_value), vec3(compression));
    vec3 input_exponent = tune_contrast * compression / (1.0 - anchor_power);
    // Black is black. Ours: so is a signal too small to divide by (under 1e-30 of the grey the
    // model is anchored on, far below a visible signal).
    float drive = MaxChannel(abs(source_ratio));
    if (drive < 1e-30) {
        return vec3(0.0);
    }
    vec3 ratio = source_ratio / drive;
    float stops_log = log2(drive) * log(2.0);
    vec3 response = vec3(0.0);
    vec3 deficit = vec3(1.0);
    for (int i = 0; i < 3; ++i) {
        if (ratio[i] > 0.0) {
            float log_u;
            float log_deficit;
            P35ResponseLogs(log(ratio[i]) + stops_log, anchor_power[i], input_exponent[i], log_u, log_deficit);
            response[i] = exp(log_u);
            deficit[i] = exp(log_deficit);
        }
    }
    float response_mean = P35Mean(response);
    vec3 residual = response_mean > 0.5 ? P35Mean(deficit) - deficit : response - response_mean;
    float residual_scale = MaxChannel(abs(residual));
    float mean = peak_value * response_mean;
    // No colour part: the grey. Ours: so is a colour part under 1e-30 of the peak, which a float
    // cannot divide by.
    if (residual_scale < 1e-30) {
        return vec3(mean);
    }
    vec3 scaled = residual / residual_scale;
    float scaled_radius = length(scaled);
    float radius = residual_scale * scaled_radius;
    vec3 direction = scaled_radius > 0.0 ? scaled / scaled_radius : vec3(0.0);
    vec3 source = ratio - P35Mean(ratio);
    float source_radius = length(source);
    if (source_radius > 0.0 && radius > 0.0) {
        vec3 midpoint = source / source_radius + direction;
        float midpoint_length = length(midpoint);
        if (midpoint_length > 0.0) {
            direction = midpoint / midpoint_length;
        }
    }
    float headroom = peak_value * P35Mean(deficit);
    vec3 actual_residual = peak_value * radius * direction;
    if (all(equal(actual_residual, vec3(0.0)))) {
        return vec3(mean);
    }
    // The exact fit into the target's range (BT.2020): the smallest face support. Written as a
    // division only where the colour part is larger than its room: elsewhere RenoDX's quotient
    // is 1 or more and changes nothing, and a float cannot hold the quotient by a very small part.
    vec3 displacement = P35TargetResidual(actual_residual, true);
    float fit = 1.0;
    for (int channel = 0; channel < 3; ++channel) {
        if (displacement[channel] > headroom) {
            fit = min(fit, headroom / displacement[channel]);
        } else if (-displacement[channel] > mean) {
            fit = min(fit, mean / -displacement[channel]);
        }
    }
    return mean + P35TargetResidual(actual_residual * fit, false);
}

// ---- ACES ----
// RenoDX tonemap/aces.hlsl and ApplyACES in tonemap.hlsl: the Academy Color Encoding System's
// reference gamut compression, reference rendering transform (glow, red modifier, global
// desaturation) and output transform with the segmented spline per AP1 channel, for a free
// peak. A film look, not a neutral curve: mid-grey stays, contrast and highlight colour change.
const mat3 RDX_AP0_TO_AP1 = mat3(
    1.451439316, -0.2365107469, -0.2149285693,
    -0.07655377328, 1.1762297, -0.09967592644,
    0.008316148397, -0.006032449794, 0.9977163014);
const mat3 RDX_AP1_TO_AP0 = mat3(
    0.6954522413, 0.1406786965, 0.1638690622,
    0.04479456338, 0.8596711184, 0.0955343182,
    -0.005525882568, 0.004025210277, 1.001500672);

struct AcesOdtConfig {
    vec2 y_min;
    vec2 y_mid;
    vec2 y_max;
    float coefs_low[6];
    float coefs_high[6];
};

float Log10(float x) {
    return log2(x) * 0.30102999566398;
}

// aces.hlsl, Interpolate1D on a table of two points.
float AcesInterpolate(vec2 first, vec2 second, float p) {
    if (p < first.x) {
        return first.y;
    }
    if (p >= second.x) {
        return second.y;
    }
    float s = (p - first.x) / (second.x - first.x);
    return first.y * (1.0 - s) + second.y * s;
}

// aces.hlsl, CreateODTConfig: the spline for a darkest and a brightest output in nits.
AcesOdtConfig AcesCreateOdtConfig(float min_y, float max_y) {
    const vec3 mid_pt = vec3(0.18, 4.8, 1.55);
    float min_lum_log10 = Log10(min_y);
    float max_lum_log10 = Log10(max_y);
    // LookUpAcesMin and LookUpAcesMax: between the SDR range (0.02 to 48 nits, 6.5 stops either
    // side) and the full range (0.0001 to 10000 nits, 15 stops under and 18 over).
    float aces_min = 0.18 * exp2(AcesInterpolate(vec2(-4.0, -15.0), vec2(Log10(0.02), -6.5), min_lum_log10));
    float aces_max = 0.18 * exp2(AcesInterpolate(vec2(Log10(48.0), 6.5), vec2(4.0, 18.0), max_lum_log10));
    vec2 log_min = vec2(Log10(aces_min), min_lum_log10);
    vec2 log_mid = vec2(Log10(mid_pt.x), Log10(mid_pt.y));
    vec2 log_max = vec2(Log10(aces_max), max_lum_log10);
    AcesOdtConfig config;
    float knot_inc_low = (log_mid.x - log_min.x) / 3.0;
    config.coefs_low[0] = log_min.y;
    config.coefs_low[1] = log_min.y;
    float min_coef = log_mid.y - mid_pt.z * log_mid.x;
    config.coefs_low[3] = mid_pt.z * (log_mid.x - 0.5 * knot_inc_low) + min_coef;
    config.coefs_low[4] = mid_pt.z * (log_mid.x + 0.5 * knot_inc_low) + min_coef;
    config.coefs_low[5] = config.coefs_low[4];
    float pct_low = AcesInterpolate(vec2(-15.0, 0.18), vec2(-6.5, 0.35), log2(aces_min / 0.18));
    config.coefs_low[2] = log_min.y + pct_low * (log_mid.y - log_min.y);
    float knot_inc_high = (log_max.x - log_mid.x) / 3.0;
    config.coefs_high[0] = mid_pt.z * (log_mid.x - 0.5 * knot_inc_high) + min_coef;
    config.coefs_high[1] = mid_pt.z * (log_mid.x + 0.5 * knot_inc_high) + min_coef;
    config.coefs_high[3] = log_max.y;
    config.coefs_high[4] = log_max.y;
    config.coefs_high[5] = log_max.y;
    float pct_high = AcesInterpolate(vec2(6.5, 0.89), vec2(18.0, 0.90), log2(aces_max / 0.18));
    config.coefs_high[2] = log_mid.y + pct_high * (log_max.y - log_mid.y);
    config.y_min = log_min;
    config.y_mid = log_mid;
    config.y_max = log_max;
    return config;
}

// aces.hlsl, SSTS (the segmented spline) with its matrix M: a value in, nits out.
float AcesSpline(float t, float c0, float c1, float c2) {
    return t * t * (0.5 * c0 - c1 + 0.5 * c2) + t * (c1 - c0) + 0.5 * (c0 + c1);
}

float AcesSsts(float x, AcesOdtConfig config) {
    float log_x = Log10(max(x, 1.175494351e-38));
    float log_y;
    if (log_x > config.y_max.x) {
        log_y = config.y_max.y;
    } else if (log_x >= config.y_mid.x) {
        float knot_coord = 3.0 * (log_x - config.y_mid.x) / (config.y_max.x - config.y_mid.x);
        int j = min(int(knot_coord), 3);
        log_y = AcesSpline(knot_coord - float(j), config.coefs_high[j], config.coefs_high[j + 1],
                           config.coefs_high[j + 2]);
    } else if (log_x > config.y_min.x) {
        float knot_coord = 3.0 * (log_x - config.y_min.x) / (config.y_mid.x - config.y_min.x);
        int j = min(int(knot_coord), 3);
        log_y = AcesSpline(knot_coord - float(j), config.coefs_low[j], config.coefs_low[j + 1],
                           config.coefs_low[j + 2]);
    } else {
        log_y = config.y_min.y;
    }
    return exp2(log_y * 3.32192809488736);
}

// aces.hlsl, GamutCompressChannel (power 1.2).
float AcesGamutCompressChannel(float dist, float lim, float thr) {
    const float pwr = 1.2;
    if (dist < thr) {
        return dist;
    }
    float scl = (lim - thr) / pow(pow((1.0 - thr) / (lim - thr), -pwr) - 1.0, 1.0 / pwr);
    float nd = (dist - thr) / scl;
    return thr + scl * nd / pow(1.0 + pow(nd, pwr), 1.0 / pwr);
}

// aces.hlsl, GamutCompress (the reference gamut compression), in AP1.
vec3 AcesGamutCompress(vec3 lin_ap1) {
    float ach = MaxChannel(lin_ap1);
    if (ach == 0.0) {
        // As RenoDX: the distances count as 0 and the colour comes out as ach, which is 0.
        return vec3(0.0);
    }
    vec3 dist = (ach - lin_ap1) / abs(ach);
    vec3 compr_dist = vec3(AcesGamutCompressChannel(dist.r, 1.147, 0.815),
                           AcesGamutCompressChannel(dist.g, 1.264, 0.803),
                           AcesGamutCompressChannel(dist.b, 1.312, 0.880));
    return ach - compr_dist * abs(ach);
}

// aces.hlsl, RRT: AP0 in, AP1 out. Ours: the square root's argument is held at 0 (it is a sum
// of squares that rounding can take under 0).
vec3 AcesRrt(vec3 aces) {
    // Glow module.
    float min_rgb = min(min(aces.r, aces.g), aces.b);
    float max_rgb = MaxChannel(aces);
    float saturation = (max(max_rgb, 1e-10) - max(min_rgb, 1e-10)) / max(max_rgb, 1e-2);
    // Ours: worked on the colour over its largest channel, so that the squares of a very bright
    // colour stay floats.
    float largest = MaxChannel(abs(aces));
    vec3 unit = largest > 0.0 ? aces / largest : vec3(0.0);
    float chroma = largest * sqrt(max(unit.b * (unit.b - unit.g) + unit.g * (unit.g - unit.r) +
                                          unit.r * (unit.r - unit.b),
                                      0.0));
    float yc_in = (aces.b + aces.g + aces.r + 1.75 * chroma) / 3.0;
    float sigmoid_x = (saturation - 0.4) / 0.2;
    float sigmoid_t = max(1.0 - abs(0.5 * sigmoid_x), 0.0);
    float glow_gain = 0.05 * 0.5 * (1.0 + sign(sigmoid_x) * (1.0 - sigmoid_t * sigmoid_t));
    const float glow_mid = 0.08;
    if (yc_in >= 2.0 * glow_mid) {
        glow_gain = 0.0;
    } else if (yc_in > 2.0 / 3.0 * glow_mid) {
        glow_gain *= glow_mid / yc_in - 0.5;
    }
    aces *= 1.0 + glow_gain;

    // Red modifier.
    float hue = 0.0;
    if (!(aces.r == aces.g && aces.g == aces.b)) {
        hue = degrees(atan(sqrt(3.0) * (aces.g - aces.b), 2.0 * aces.r - aces.g - aces.b));
    }
    if (hue < 0.0) {
        hue += 360.0;
    }
    float centered_hue = clamp(hue, 0.0, 360.0);
    if (centered_hue > 180.0) {
        centered_hue -= 360.0;
    }
    float hue_weight = smoothstep(0.0, 1.0, 1.0 - abs(2.0 * centered_hue / 135.0));
    hue_weight *= hue_weight;
    aces.r += hue_weight * saturation * (0.03 - aces.r) * (1.0 - 0.82);

    // To the rendering space, then the global desaturation.
    aces = clamp(aces, 0.0, 65535.0);
    vec3 rgb_pre = clamp(aces * RDX_AP0_TO_AP1, 0.0, 65504.0);
    return mix(vec3(dot(rgb_pre, RDX_Y_AP1)), rgb_pre, 0.96);
}

// tonemap.hlsl, ApplyACES (gamma correction left out: ours is in the decode) with aces.hlsl,
// RGCAndRRTAndODT. c in units of reference white.
vec3 RdxAces(vec3 c, float peak_value) {
    const float mid_gray_scale = 0.18 / 0.10;
    float aces_min = 0.0001 / max(reference_white, 1.0) / mid_gray_scale;
    float aces_max = peak_value / mid_gray_scale;
    vec3 color = AcesGamutCompress(c * RDX_BT709_TO_AP1);
    color = AcesRrt(color * RDX_AP1_TO_AP0);
    AcesOdtConfig config = AcesCreateOdtConfig(aces_min * 48.0, aces_max * 48.0);
    color = clamp(vec3(AcesSsts(color.r, config), AcesSsts(color.g, config), AcesSsts(color.b, config)), 0.0,
                  65535.0);
    return (color * RDX_AP1_TO_BT709) * (mid_gray_scale / 48.0);
}

// Our own roll-off: nothing up to half the peak, then extended Reinhard that reaches the peak
// at the white clip and joins with slope 1 (RenoDX's ReinhardPiecewiseExtended joins with a
// kink).
float RollOff(float x, float peak_value, float clip) {
    float k = 0.5 * peak_value;
    if (x <= k) {
        return x;
    }
    if (x >= clip) {
        return peak_value;
    }
    float t = (x - k) / (peak_value - k);
    float w = (clip - k) / (peak_value - k);
    return k + (peak_value - k) * t * (1.0 + t / (w * w)) / (1.0 + t);
}

// One of our two plain curves on a value.
float PlainCurve(uint mapper, float x, float peak_value, float clip) {
    return mapper == MAPPER_CLIP ? min(x, peak_value) : RollOff(x, peak_value, clip);
}

// A plain curve on a colour, as RenoDX scales its curves: by the brightness, per channel, or by
// the largest channel.
vec3 ApplyPlainCurve(uint mapper, vec3 c, float peak_value, float clip) {
    uint scaling = TuneScaling();
    if (scaling == SCALING_PER_CHANNEL) {
        // The curve on each channel that is above 0. Ours: a channel under 0 (a colour outside
        // BT.709) is scaled by the ratio of the most compressed channel, so the colour's
        // brightness is not taken apart; at 0 this meets the curve without a step.
        vec3 positive = max(c, 0.0);
        vec3 mapped = vec3(PlainCurve(mapper, positive.r, peak_value, clip),
                           PlainCurve(mapper, positive.g, peak_value, clip),
                           PlainCurve(mapper, positive.b, peak_value, clip));
        float ratio = 1.0;
        for (int i = 0; i < 3; ++i) {
            if (positive[i] > 0.0) {
                ratio = min(ratio, mapped[i] / positive[i]);
            }
        }
        return mapped + min(c, 0.0) * ratio;
    }
    float key = scaling == SCALING_MAX_CHANNEL ? MaxChannel(abs(c)) : TuneLuminance(c);
    if (key <= 0.0) {
        return c;
    }
    return c * (PlainCurve(mapper, key, peak_value, clip) / key);
}

// RenoDX tonemap/reno_drt.hlsl, renodrt::BT709(float3, Config) with the Daniele curve (the
// tone map method RenoDX's template uses: RENODX_RENO_DRT_TONE_MAP_METHOD in draw.hlsl), and the
// sliders as RenoDX's tonemap.hlsl hands them over: mid-grey 0.18 in and out, no clamp colour
// space, no clamp peak (the limit below does that for every tone mapper).
vec3 RenoDrt(vec3 bt709, float peak_value) {
    uint space = TuneWorkingSpace();
    uint scaling = TuneScaling();
    vec3 input_color = FromBt709(bt709, space);
    if (space == SPACE_AP1) {
        input_color = max(input_color, 0.0);
    }
    float y_original = LuminanceIn(input_color, space);
    // Ours: a brightness under 0 (a colour whose negative channels outweigh the others) counts
    // as 0.
    float y = max(y_original, 0.0) * tune_exposure;
    y = GradeHighlights(y, tune_highlights, MID_GREY);
    y = GradeShadows(y, tune_shadows, MID_GREY);
    float n = peak_value * 100.0;
    vec3 color_output;
    if (scaling == SCALING_PER_CHANNEL) {
        vec3 per_channel_color = input_color * (y_original > 0.0 ? y / y_original : 0.0);
        color_output = clamp(vec3(RdxDaniele(per_channel_color.r, n, tune_contrast, MID_GREY, 18.0, tune_flare),
                                  RdxDaniele(per_channel_color.g, n, tune_contrast, MID_GREY, 18.0, tune_flare),
                                  RdxDaniele(per_channel_color.b, n, tune_contrast, MID_GREY, 18.0, tune_flare)),
                             0.0, peak_value);
    } else {
        if (scaling == SCALING_MAX_CHANNEL) {
            input_color *= y_original > 0.0 ? y / y_original : 1.0;
            y_original = MaxChannel(abs(input_color));
            y = y_original;
        }
        float y_new = clamp(RdxDaniele(y, n, tune_contrast, MID_GREY, 18.0, tune_flare), 0.0, peak_value);
        color_output = input_color * (y_original > 0.0 ? y_new / y_original : 0.0);
    }
    color_output = ToBt709(color_output, space);
    if (tune_dechroma != 0.0 || tune_saturation != 1.0 || tune_hue_correction != 0.0 ||
        tune_highlight_blowout != 0.0) {
        uint processor = TuneHueProcessor();
        vec3 perceptual = ToPerceptual(color_output, processor);
        if (tune_hue_correction != 0.0) {
            perceptual.yz = BlendKeepLength(perceptual.yz, ToPerceptual(bt709, processor).yz, tune_hue_correction);
        }
        color_output = ScaleChroma(perceptual, ChromaScale(y_original), processor);
    }
    return color_output;
}

// No channel above the peak: the brightness first, then the colour towards grey of that
// brightness. Ours; RenoDX's own "clamp peak" cuts each channel, which shifts the hue.
vec3 TuneLimit(vec3 c, float peak_value) {
    float y = TuneLuminance(c);
    if (y > peak_value) {
        c *= peak_value / y;
        y = peak_value;
    }
    float m = MaxChannel(c);
    if (m > peak_value && m > y) {
        c = y + (c - y) * ((peak_value - y) / (m - y));
    }
    return min(c, vec3(peak_value));
}

// The tone mapper. c in units of reference white.
vec3 TuneToneMap(vec3 c, float peak_value) {
    uint mapper = TuneMapper();
    if (mapper == MAPPER_PSYCHOV) {
        // PsychoV fits its result into BT.2020's range itself: no BT.2020 channel above the
        // peak. The limit below would change its colours.
        return PsychoV35(c, peak_value);
    }
    vec3 mapped;
    if (mapper == MAPPER_RENODRT) {
        mapped = RenoDrt(c, peak_value);
    } else if (mapper == MAPPER_ACES) {
        mapped = RdxAces(c, peak_value);
    } else {
        float clip = max(tune_white_clip / max(reference_white, 1.0), peak_value);
        mapped = ApplyPlainCurve(mapper, c, peak_value, clip);
        if (TuneScaling() == SCALING_PER_CHANNEL && tune_hue_correction > 0.0) {
            mapped = CorrectHue(mapped, c, tune_hue_correction, TuneHueProcessor());
        }
    }
    return TuneLimit(mapped, peak_value);
}

// An SDR picture stretched into the HDR range. c in units of reference white, brightness 0..1.
// 1: RenoDX tonemap/neutwo.hlsl, inverse::Neutwo, by the brightness: black stays, the bright
// parts rise most, white lands on white + (peak - white) * strength. 2: RenoDX
// inverse_tonemap.hlsl, bt2446a::BT709 (ITU-R BT.2446 method A) to the same target.
vec3 TuneSdrToHdrMap(vec3 c, float peak_value) {
    float target = 1.0 + (max(peak_value, 1.0) - 1.0) * tune_sdr_boost;
    if (target <= 1.0) {
        return c;
    }
    if (TuneSdrToHdr() == 2u) {
        const vec3 k = RDX_Y_BT2020;
        vec3 color = pow(clamp(c * RDX_BT709_TO_BT2020, 0.0, 1.0), vec3(1.0 / 2.4));
        float y_tmo = dot(color, k);
        vec3 chromas_bt2020 = 2.0 - 2.0 * k;
        vec3 chromas_sdr = (color - y_tmo) / chromas_bt2020;
        float y_sdr = y_tmo + max(0.1 * chromas_sdr.r, 0.0);
        const float gamma = 1.0 / 2.4;
        float sdr_nits = max(reference_white, 1.0);
        float p_sdr = 1.0 + 32.0 * pow(sdr_nits / 10000.0, gamma);
        float y_c = log(y_sdr * (p_sdr - 1.0) + 1.0) / log(p_sdr);
        float y_p_0 = y_c / 1.0770;
        float y_p_2 = (y_c - 0.5) / 0.5;
        float y_p_1 = (-2.7811 + sqrt(max(4.83307641 - 4.604 * y_c, 0.0))) / -2.302;
        // Ours, the one place this method differs from RenoDX: the three pieces of ITU-R BT.2446
        // do not quite meet at its two joins (0.7399 and 0.9909 are rounded), and RenoDX's choice
        // between them lets the brightness fall there (a grey of 75.65 nits comes out 0.35 nits
        // darker than the grey just under it, at reference white 250 and peak 550). The middle
        // piece is held between the two joins and the upper piece takes over where it is the
        // larger one, so the curve has no step and never falls. Everywhere else the value is
        // RenoDX's.
        float y_p = y_p_0 <= 0.7399 ? y_p_0 : max(clamp(y_p_1, 0.7399, 0.9909), y_p_2);
        float p_hdr = 1.0 + 32.0 * pow(target * sdr_nits / 10000.0, gamma);
        float y_hdr = (pow(p_hdr, y_p) - 1.0) / (p_hdr - 1.0);
        float col_scale = y_hdr > 0.0 ? y_sdr / (1.1 * y_hdr) : 1.0;
        color = pow(clamp(chromas_bt2020 * chromas_sdr / col_scale + y_hdr, 0.0, 1.0), vec3(2.4)) * target;
        return color * RDX_BT2020_TO_BT709;
    }
    float x = clamp(TuneLuminance(c), 0.0, 1.0);
    if (x <= 0.0) {
        return c;
    }
    return c * (RdxInverseNeutwoUnit(x, target) / x);
}

// A colour outside BT.2020 (a scRGB layer can hold one) is brought to its edge: a BT.2020 channel
// is held at a ten-thousandth of the largest one under 0. No output can show such a colour, and
// the colour models behind the controls have no place for it. A colour inside BT.2020, and one
// on its edge with the rounding of a decode on it, is not touched; the floor is not 0 so that
// the two cases meet without a step.
vec3 TuneIntoBt2020(vec3 c) {
    vec3 wide = c * RDX_BT709_TO_BT2020;
    float lowest = -1e-4 * MaxChannel(abs(wide));
    if (min(min(wide.r, wide.g), wide.b) >= lowest) {
        return c;
    }
    return max(wide, lowest) * RDX_BT2020_TO_BT709;
}

// The stage: linear BT.709 nits in and out. Only called while Tuning().
vec3 Tune(vec3 nits) {
    float white = max(reference_white, 1.0);
    float peak_value = max(peak / white, 1.0);
    vec3 c = TuneIntoBt2020(nits / white);
    if (TuneSdrToHdr() != 0u) {
        c = TuneSdrToHdrMap(c, peak_value);
    }
    uint mapper = TuneMapper();
    // RenoDRT and PsychoV apply the sliders themselves, in their own order and colour model, as
    // in RenoDX.
    bool own_grading = mapper == MAPPER_RENODRT || mapper == MAPPER_PSYCHOV;
    if (!own_grading) {
        if ((tune & TUNE_BRIGHTNESS) != 0u) {
            c = TuneBrightness(c);
        }
        if ((tune & TUNE_COLOUR) != 0u) {
            c = TuneColour(c);
        }
    }
    if (mapper != MAPPER_OFF) {
        c = TuneToneMap(c, peak_value);
    }
    return c * white;
}

// Linear BT.709 in nits.
vec3 Decode(vec3 c) {
    if (input_encoding == 1) {
        return BT2020_TO_BT709 * PqToNits(c);
    }
    if (input_encoding == 2) {
        return c * nits_per_unit;
    }
    if (TuneGamma() != 0u) {
        // Gamma correction, as RenoDX's renodx::color::correct::Gamma gives it for a value that
        // arrives sRGB-coded: the coded value through the plain 2.2 or 2.4 power.
        return pow(clamp(c, 0.0, 1.0), vec3(TuneGamma() == 1u ? 2.2 : 2.4)) * reference_white;
    }
    return SrgbToLinear(clamp(c, 0.0, 1.0)) * reference_white;
}

vec3 Encode(vec3 nits) {
    if (output_encoding == 1) {
        return NitsToPq(max(BT709_TO_BT2020 * nits, 0.0));
    }
    if (output_encoding == 2) {
        return nits / SCRGB_NITS;
    }
    vec3 c = max(nits / reference_white, 0.0);
    // Extended Reinhard on the brightest channel, so hue holds as highlights roll off
    float m = max(max(c.r, c.g), c.b);
    if (m > 0.0) {
        float w = max(peak / reference_white, 1.0);
        c *= (1.0 + m / (w * w)) / (1.0 + m);
    }
    return LinearToSrgb(clamp(c, 0.0, 1.0));
}

// PQ in and out: blended in linear BT.2020 nits, without a round trip through BT.709.
bool PqToPq() {
    return input_encoding == 1 && output_encoding == 1;
}

// The alpha of a tuned layer: a value that is not a number counts as 0, and it stays in 0..1.
// Without tuning (tune == 0) it is used as it is.
float TuneAlpha(float alpha) {
    if (tune == 0u) {
        return alpha;
    }
    return isnan(alpha) ? 0.0 : clamp(alpha, 0.0, 1.0);
}

// A texel in linear nits, premultiplied by alpha when the layer is. Its alpha goes through
// TuneAlpha here already, so a bad one does not reach its neighbours through the filter.
vec4 DecodeTexel(ivec2 texel) {
    vec4 src = texelFetch(input_texture, texel, 0);
    float alpha = TuneAlpha(src.a);
    vec3 color = src.rgb;
    if (premultiplied != 0) {
        color = alpha > 0.0 ? color / alpha : vec3(0.0);
    }
    vec3 nits = PqToPq() ? PqToNits(color) : Decode(color);
    return vec4(premultiplied != 0 ? nits * alpha : nits, alpha);
}

vec3 EncodeBlended(vec3 nits) {
    return PqToPq() ? NitsToPq(max(nits, 0.0)) : Encode(nits);
}

// The largest value a scRGB picture can hold: a half float, 65504 units of 80 nits. What comes
// into the tuning is held inside it.
const float TUNE_MAX_NITS = 65504.0 * 80.0;
// The largest value a tuned layer puts out: 64512 units of 80 nits, 1.5 % under the largest half
// float (and the cap of the DLSS HDR output). The room is for the blend that follows this shader:
// a layer's premultiplied colour and its alpha are rounded to half floats separately, and
// 65504 * a + 65504 * (1 - a) then rounds past the largest half float (43680 + 65504 *
// (1 - 0.66650390625) = 65525.3 for an alpha of two thirds), which a half float stores as
// infinity. A PQ output is held to its own 10000 nits by its encoder, in BT.2020.
const float TUNE_MAX_OUT_NITS = 64512.0 * 80.0;

// A value that is not a number counts as 0, and everything is held inside -limit..limit.
vec3 TuneSanitize(vec3 c, float limit) {
    c = mix(c, vec3(0.0), isnan(c));
    return clamp(c, vec3(-limit), vec3(limit));
}

// The picture tuning on a decoded colour: linear nits as Decode gives them (BT.709) or, PQ in
// and out, as DecodeTexel does (BT.2020). Without tuning (tune == 0) the colour comes back as it
// is. With any of it, the gamma correction alone included, what comes in is made a finite colour
// first and what goes out is held inside the range a half float output can store and blend,
// whatever the controls and the tone mapper choice, Off included.
vec3 TuneLayer(vec3 nits) {
    if (tune == 0u) {
        return nits;
    }
    if (!Tuning()) {
        // The gamma correction alone: it is in the decode, nothing more to do here.
        return TuneSanitize(nits, TUNE_MAX_OUT_NITS);
    }
    nits = TuneSanitize(nits, TUNE_MAX_NITS);
    vec3 tuned = PqToPq() ? Tune(nits * RDX_BT2020_TO_BT709) * RDX_BT709_TO_BT2020 : Tune(nits);
    return TuneSanitize(tuned, TUNE_MAX_OUT_NITS);
}

void main() {
    vec2 uv = source_crop.xy + posPos.xy * source_crop.zw;
    if (tune == 0u && input_encoding == output_encoding && input_encoding != 1 &&
        (input_encoding != 2 || nits_per_unit == SCRGB_NITS)) {
        // Already in the output's encoding: only scaled. (PQ is filtered in linear light below.)
        frag_color = texture(input_texture, uv);
        return;
    }
    if (input_encoding == 2) {
        // Linear already: the sampler's filtering is in linear light.
        vec4 src = texture(input_texture, uv);
        src.a = TuneAlpha(src.a);
        if (premultiplied != 0) {
            vec3 color = src.a > 0.0 ? src.rgb / src.a : vec3(0.0);
            frag_color = vec4(Encode(TuneLayer(Decode(color))) * src.a, src.a);
            return;
        }
        frag_color = vec4(Encode(TuneLayer(Decode(src.rgb))), src.a);
        return;
    }
    // Bilinear filtering in linear light: the four texels are decoded before they are blended
    // (filtering sRGB or PQ values first darkens edges when the layer is scaled).
    ivec2 size = textureSize(input_texture, 0);
    vec2 position = uv * vec2(size) - 0.5;
    ivec2 base = ivec2(floor(position));
    vec2 f = position - vec2(base);
    ivec2 last = size - 1;
    // A texel per pixel: sampling texel centres alone doesn't show it, as a layer scaled slightly
    // (1920 to 1919 pixels) samples within 1/256 of them near its edges too.
    vec2 texels_per_pixel = abs(source_crop.zw) * vec2(size) / vec2(destination_size);
    bool unscaled = all(lessThan(abs(texels_per_pixel - 1.0), vec2(1.0 / 65536.0)));
    vec4 linear;
    if (PqToPq() && unscaled && all(lessThan(min(f, 1.0 - f), vec2(1.0 / 256.0)))) {
        ivec2 nearest = clamp(ivec2(floor(position + 0.5)), ivec2(0), last);
        if (!Tuning()) {
            // Unscaled: the nearest texel as it is.
            frag_color = texelFetch(input_texture, nearest, 0);
            return;
        }
        // Unscaled and tuned: the nearest texel alone, decoded, tuned and encoded again.
        linear = DecodeTexel(nearest);
    } else {
        vec4 t00 = DecodeTexel(clamp(base, ivec2(0), last));
        vec4 t10 = DecodeTexel(clamp(base + ivec2(1, 0), ivec2(0), last));
        vec4 t01 = DecodeTexel(clamp(base + ivec2(0, 1), ivec2(0), last));
        vec4 t11 = DecodeTexel(clamp(base + ivec2(1, 1), ivec2(0), last));
        linear = mix(mix(t00, t10, f.x), mix(t01, t11, f.x), f.y);
    }
    linear.a = TuneAlpha(linear.a);
    if (premultiplied != 0) {
        vec3 color = linear.a > 0.0 ? linear.rgb / linear.a : vec3(0.0);
        frag_color = vec4(EncodeBlended(TuneLayer(color)) * linear.a, linear.a);
        return;
    }
    frag_color = vec4(EncodeBlended(TuneLayer(linear.rgb)), linear.a);
}
