// The player's own colours (picture.hpp's colours_of): the last thing done to the picture, as it is drawn into
// the window. A constant of the pipeline's: with nothing asked for, the driver leaves the term out.
layout(constant_id = 0) const bool GRADED = false;
// `red`, `green`, `blue`: each result's share of the three, and what is added; `power`: 1 / gamma.
vec3 graded(vec3 c, vec4 red, vec4 green, vec4 blue, float power) {
    if (!GRADED) return c;
    const vec4 from = vec4(c, 1.0);
    const vec3 colour = clamp(vec3(dot(red, from), dot(green, from), dot(blue, from)), 0.0, 1.0);
    if (power == 1.0) return colour;
    return pow(colour, vec3(power));
}
