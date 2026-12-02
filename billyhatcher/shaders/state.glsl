// The per-draw GX state (gx.hpp's State: keep the two in step), as the frame keeps it: in
// blocks of 256 bytes (sixteen vectors), a state sharing each block that is the same as the
// state's before (gx.hpp's States). The buffer holds the frame's blocks; pc.blocks says where
// each of the draw's state's twenty starts (in vectors). Every member is 16-byte vectors, so
// none crosses a block.
struct Light {
    vec4 color, cosatt, distatt, pos, dir;
};
layout(std430, set = 0, binding = 0) readonly buffer States {
    uvec4 st[];
};
layout(push_constant) uniform Push {
    uvec4 blocks[5];
    uint has;    // gx::Has
    uint flags;  // 1: the blend reads source alpha: the TEV's alpha is written (a constant
                 // alpha then comes from a second pass, renderer.cpp), unless 0x200: the
                 // constant is written and ocol1 carries the TEV's alpha (dual-source blending);
                 // bits 4-5: a logic op's help (1 output 0, 2 output 1, 3 invert the output);
                 // 0x100: true colour (eight bits a channel in an EFB with alpha, no dither)
    float scale; // EFB pixels to target pixels
    float point_size;  // points: in target pixels
    float scale_x;     // the same across: more than `scale` where the picture is shown wider than drawn for
} pc;

// The state's vector v (State's members in order, 16 bytes each).
uvec4 state_u(uint v) {
    uint b = v >> 4;
    return st[pc.blocks[b >> 2][b & 3u] + (v & 15u)];
}
vec4 state_f(uint v) { return uintBitsToFloat(state_u(v)); }
ivec4 state_i(uint v) { return ivec4(state_u(v)); }
// Where each member starts, in vectors (gx.hpp's static_asserts check the same).
vec4 st_posmtx(uint i) { return state_f(i); }               // 64
vec4 st_nrmmtx(uint i) { return state_f(64u + i); }         // 32
vec4 st_postmtx(uint i) { return state_f(96u + i); }        // 64
Light st_light(uint i) {                                    // 8 of 5
    uint v = 160u + i * 5u;
    return Light(state_f(v), state_f(v + 1u), state_f(v + 2u), state_f(v + 3u), state_f(v + 4u));
}
vec4 st_projection(uint i) { return state_f(200u + i); }    // 4
vec4 st_pixel_center() { return state_f(204u); }
ivec4 st_materials(uint i) { return state_i(205u + i); }    // 4
uvec4 st_xf(uint i) { return state_u(209u + i); }           // 8
// bp: 217, 64
ivec4 st_texdims(uint i) { return state_i(281u + i); }      // 8
ivec4 st_tev_regs(uint i) { return state_i(289u + i); }     // 4
ivec4 st_konst(uint i) { return state_i(293u + i); }        // 4
ivec4 st_indmtx(uint i) { return state_i(297u + i); }       // 6
ivec4 st_misc(uint i) { return state_i(303u + i); }         // 4
vec4 st_fog(uint i) { return state_f(307u + i); }           // 2
vec4 st_fog_range(uint i) { return state_f(309u + i); }     // 3

uint bp_dyn(uint i) { return state_u(217u + (i >> 2))[i & 3u]; }
#ifndef BP_SPECIALIZED  // gx.frag reads the shape registers from specialisation constants
uint bp(uint i) { return bp_dyn(i); }
#endif
uint bits(uint v, uint at, uint n) { return bitfieldExtract(v, int(at), int(n)); }
