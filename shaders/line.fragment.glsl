layout (std140) uniform LineEvaluatedPropsUBO {
    highp vec4 u_color;
    lowp float u_blur;
    lowp float u_opacity;
    mediump float u_gapwidth;
    lowp float u_offset;
    mediump float u_width;
    lowp float u_floorwidth;
    lowp float props_pad1;
    lowp float props_pad2;
    highp float u_traffic_origin;
};

#ifndef HAS_UNIFORM_u_traffic_code
layout (std140) uniform GlobalPaintParamsUBO {
    highp vec2 u_pattern_atlas_texsize;
    highp vec2 u_units_to_pixels;
    highp vec2 u_world_size;
    highp float u_camera_to_center_distance;
    highp float u_symbol_fade_change;
    highp float u_aspect_ratio;
    highp float u_pixel_ratio;
    highp float u_map_zoom;
    lowp float global_pad1;
    highp vec4 u_traffic_widths[5];
    highp vec4 u_traffic_scales;
    highp vec4 u_traffic_outline;
    highp vec4 u_traffic_insets;
    highp vec4 u_traffic_palette[4];
};
#endif

in vec2 v_width2;
in vec2 v_normal;
in float v_gamma_scale;

#pragma mapbox: define highp vec4 color
#pragma mapbox: define lowp float blur
#pragma mapbox: define lowp float opacity

#if !defined(HAS_UNIFORM_u_traffic_code) && !defined(HAS_UNIFORM_u_path_distance) && !defined(HAS_UNIFORM_u_no_traffic_atlas)
uniform highp sampler2D u_traffic_atlas;
#endif
flat in highp float v_marker_column;
#ifndef HAS_UNIFORM_u_traffic_code
flat in highp int v_traffic_code;

// The palette lookup of the vertex shader. It copies decode_color of the vertex prelude in highp,
// because the fragment default precision is mediump.
highp vec4 traffic_color(highp int index) {
    if (index < 1 || index > 8) return vec4(0.0);
    highp vec4 pair = u_traffic_palette[(index - 1) / 2];
    highp ivec2 encoded = ivec2(index % 2 == 1 ? pair.xy : pair.zw);
    highp ivec2 high = encoded / 256;
    highp vec4 unpacked = vec4(high.x, encoded.x - high.x * 256, high.y, encoded.y - high.y * 256);
    return unpacked / 255.0;
}
#else
flat in highp vec4 v_traffic_outline;
flat in highp vec4 v_traffic_edges;
#endif
in highp float v_marker_phase;

void main() {
    #pragma mapbox: initialize highp vec4 color
    #pragma mapbox: initialize lowp float blur
    #pragma mapbox: initialize lowp float opacity
#ifndef HAS_UNIFORM_u_traffic_code
    // The same decode as in the vertex shader.
    highp int code = abs(v_traffic_code);
    highp int marker = code / 256;
    bool speedProfile = marker > 0 && u_traffic_scales.z > 0.0;
    bool split = ((max(marker - 1, 0) / 8) % 2) != 0;
    bool colored = speedProfile && v_traffic_code > 0;
    highp vec4 traffic_left_color = colored ? traffic_color(code % 16) : vec4(0.0);
#ifdef HAS_UNIFORM_u_color
    highp vec4 traffic_right_color = colored ? traffic_color((code / 16) % 16) : vec4(0.0);
    if (traffic_right_color.a > 0.0) color = traffic_right_color;
#endif
    // Named like the flat input of variant A, which this variant does not have.
    highp vec4 v_traffic_edges = vec4(speedProfile ? 1.0 : 0.0,
        split ? u_traffic_insets.y : u_traffic_insets.x, split ? u_traffic_insets.z : -1.0, u_traffic_insets.w);
#else
    highp vec4 traffic_left_color = vec4(0.0);
#endif

    // Calculate the distance of the pixel from the line in pixels.
    if (v_normal.x < 0.0) discard;
    float dist = length(v_normal) * v_width2.s;

    // Calculate the antialiasing fade factor. This is either when fading in
    // the line in case of an offset line (v_width2.t) or when fading out
    // (v_width2.s)
    float blur2 = (blur + 1.0 / DEVICE_PIXEL_RATIO) * v_gamma_scale;
    float alpha = clamp(min(dist - (v_width2.t - blur2), v_width2.s - dist) / blur2, 0.0, 1.0);

    vec4 side_color = (v_normal.y > 0.0 && traffic_left_color.a > 0.0) ? traffic_left_color : color;
#ifndef HAS_UNIFORM_u_traffic_code
    if (v_traffic_edges.x > 0.5) {
        if (v_traffic_edges.z == 0.0 && traffic_left_color.a > 0.0)
            side_color = mix(color, traffic_left_color, clamp(0.5 + v_normal.y * 0.5 * v_traffic_edges.w, 0.0, 1.0));
        highp float transverse = abs(v_normal.y);
        // Blend adjacent base texture texels at their original positions across the road.
        highp float paint = v_traffic_edges.y > 0.0
            ? clamp(0.5 + ((1.0 - transverse) * 0.5 - v_traffic_edges.y) * v_traffic_edges.w, 0.0, 1.0) : 1.0;
        if (v_traffic_edges.z > 0.0)
            paint = min(paint, clamp(0.5 + (transverse * 0.5 - v_traffic_edges.z) * v_traffic_edges.w, 0.0, 1.0));
        side_color = mix(u_traffic_outline, side_color, paint);
    }
#endif
#if !defined(HAS_UNIFORM_u_traffic_code) && !defined(HAS_UNIFORM_u_path_distance) && !defined(HAS_UNIFORM_u_no_traffic_atlas)
    if (v_marker_column >= 1.0 && v_marker_column <= 8.0) {
        highp float across = clamp(v_normal.y * 0.5 + 0.5, 0.001, 0.999);
        highp float phase = v_marker_phase;
        vec4 mark = texture(u_traffic_atlas, vec2((v_marker_column - 1.0 + across) / 8.0, phase));
        side_color = mark + side_color * (1.0 - mark.a);
    }
#endif
    fragColor = side_color * (alpha * opacity);

#ifdef OVERDRAW_INSPECTOR
    fragColor = vec4(1.0);
#endif
}
