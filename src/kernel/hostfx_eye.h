/**
 * The eye: where the title's camera is and which way it looks, for a shader
 * that needs a pixel's place or view direction in the world (NV_HOST_FX_EYE,
 * nv2a_pb_state.h). A C string to put in front of the shader's own text,
 * and the layout of its constant buffer (b7), which only shaders that
 * declare it read; eye_bind (nv2a_draw_d3d11.c) fills and binds it.
 *
 *   eye_ray(px)        the pixel's ray in camera space as hostfx_view.h's
 *                      (x right, y up, z the distance in front), z = 1:
 *                      times a distance it is that point
 *   eye_dir(px)        from the camera to the pixel, in the world, length 1
 *   eye_world(px, d)   the world place of what the pixel shows at distance d
 *                      in front of the camera (hfx_dist of its depth value,
 *                      or SV_Position.w where the projection's w is it)
 *   px: SV_Position.xy, host pixels of the surface the eye was sent for.
 *
 * eye_o.y is 1 while the eye is known for the surface being drawn, else
 * everything in the buffer is 0: every user of it must be off then.
 */
#ifndef HOSTFX_EYE_H
#define HOSTFX_EYE_H

/* cbuffer Eye in floats: rows x, y, z (12), rectangle (4), planes and
 * projection (4), options (4). */
#define EYE_CB_FLOATS 24
enum {
    EYE_ROW_X = 0, EYE_ROW_Y = 4, EYE_ROW_Z = 8,    /* world = row . point + w */
    EYE_RECT = 12,              /* x0, y0, 1 / w, 1 / h (host pixels) */
    EYE_PROJ = 16,              /* near, far, 1 / |m00|, 1 / |m11| */
    EYE_RIM = 20,               /* eye_o.x: the rim light's strength, 0 off */
    EYE_KNOWN = 21,             /* eye_o.y */
    EYE_SHINE = 22,             /* eye_o.z: a character's shine
                                 * (NV_HOST_FX_CHAR_LOOK), 0 none */
    EYE_SHARP = 23              /* eye_o.w: its sharpness */
};

#define HOSTFX_EYE_HLSL \
"cbuffer Eye : register(b7) {\n" \
"  float4 eye_x; float4 eye_y; float4 eye_z;\n" \
"  float4 eye_r; float4 eye_p; float4 eye_o;\n" \
"};\n" \
"float3 eye_ray(float2 px) {\n" \
"  float2 ndc = (px - eye_r.xy) * eye_r.zw * float2(2, -2) + float2(-1, 1);\n" \
"  return float3(ndc * eye_p.zw, 1.0);\n" \
"}\n" \
"float3 eye_dir(float2 px) {\n" \
"  float3 c = eye_ray(px);\n" \
"  float3 v = float3(dot(eye_x.xyz, c), dot(eye_y.xyz, c), dot(eye_z.xyz, c));\n" \
"  return v / sqrt(max(dot(v, v), 1e-12));\n" \
"}\n" \
"/* The same in the title's own view space, where its programs light: x\n" \
"   right, y up, z the way its camera counts it (the rows' handedness). */\n" \
"float3 eye_view(float2 px) {\n" \
"  float3 c = eye_ray(px);\n" \
"  c.z = dot(cross(eye_x.xyz, eye_y.xyz), eye_z.xyz) < 0.0 ? -1.0 : 1.0;\n" \
"  return c / sqrt(dot(c, c));\n" \
"}\n" \
"float3 eye_world(float2 px, float dist) {\n" \
"  float4 c = float4(eye_ray(px) * dist, 1.0);\n" \
"  return float3(dot(eye_x, c), dot(eye_y, c), dot(eye_z, c));\n" \
"}\n"

#endif
