#pragma once
// GPU object renderer core. Written from scratch, plain OpenGL ES 2.0 calls only.
//
// Every sprite of a batch lives permanently in a vertex buffer. The vertex shader
// looks its color up in a small palette texture and applies the screen-edge fade.
// Per frame the CPU only uploads the palette. Per screen or so of travel it
// rebuilds a list of the sprites near the camera.

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <string>
#include <vector>

namespace gpu {

constexpr int kPaletteWidth = 256;
constexpr int kPaletteHeight = 16;
constexpr int kPaletteSize = kPaletteWidth * kPaletteHeight;
constexpr int kMaxGroups = 4096;                // moving groups, two pixels each
constexpr int kGroupRows = kMaxGroups * 2 / kPaletteWidth;
constexpr int kTextureHeight = kPaletteHeight + kGroupRows;
constexpr int kPaletteUnit = 7;
constexpr float kMargin = 300.f;      // extra area kept ready around the screen
constexpr float kMoveStep = 100.f;    // groups may move this far before lists are rebuilt
constexpr float kFadeDistance = 70.f; // edge fade length, in level units

struct Vertex { // 20 bytes: big levels have hundreds of thousands of these
    float x, y;
    float centerX;
    uint16_t palette;
    uint16_t flags; // 1 = premultiplied, 2 = no edge fade, the rest is group * 4
    uint16_t u, v;  // 0 - 65535 across the sprite sheet
};
static_assert(sizeof(Vertex) == 20);

inline Vertex makeVertex(float x, float y, float centerX, int palette, int flags, int group, float u, float v) {
    auto pack = [](float f) {
        return static_cast<uint16_t>(std::lround(std::clamp(f, 0.f, 1.f) * 65535.f));
    };
    return {
        x, y, centerX, static_cast<uint16_t>(palette), static_cast<uint16_t>(flags + group * 4), pack(u), pack(v)
    };
}

// One number in four bytes: 1/256 steps, sign in the top bit.
inline void encode(uint8_t* out, float value) {
    auto n = static_cast<uint32_t>(std::min(std::abs(value), 8000000.f) * 256.f + 0.5f);
    out[0] = n & 255;
    out[1] = (n >> 8) & 255;
    out[2] = (n >> 16) & 255;
    out[3] = ((n >> 24) & 127) | (value < 0 ? 128 : 0);
}

// Where every group is now, compared with where it was when the level was read.
struct Motion {
    std::vector<float> xy = std::vector<float>(kMaxGroups * 2, 0.f);
    std::vector<float> snapshot = xy;
    unsigned epoch = 0;

    void check(int groups) {
        for (int i = 0; i < groups * 2; i++) {
            if (std::abs(xy[i] - snapshot[i]) > kMoveStep) {
                snapshot = xy;
                epoch++;
                return;
            }
        }
    }
};

struct Sprite {
    Vertex v[4]; // bottom-left, bottom-right, top-left, top-right
    int z = 0;
};

struct Rect {
    float minX = 0, minY = 0, maxX = 0, maxY = 0;
    bool contains(Rect const& o) const {
        return o.minX >= minX && o.maxX <= maxX && o.minY >= minY && o.maxY <= maxY;
    }
    bool touches(Rect const& o) const {
        return o.maxX >= minX && o.minX <= maxX && o.maxY >= minY && o.minY <= maxY;
    }
};

// Area of the z = 0 plane that a column-major matrix puts on screen.
inline bool visibleArea(float const* m, Rect& out) {
    double a = m[0], b = m[4], c = m[12];
    double d = m[1], e = m[5], f = m[13];
    double g = m[3], h = m[7], i = m[15];
    double A = e * i - f * h, B = c * h - b * i, C = b * f - c * e;
    double D = f * g - d * i, E = a * i - c * g, F = c * d - a * f;
    double G = d * h - e * g, H = b * g - a * h, I = a * e - b * d;
    if (std::abs(a * A + b * D + c * G) < 1e-20) return false;

    bool first = true;
    for (int k = 0; k < 4; k++) {
        double nx = (k & 1) ? 1 : -1, ny = (k & 2) ? 1 : -1;
        double w = G * nx + H * ny + I;
        if (!std::isfinite(w) || std::abs(w) < 1e-20) return false;
        float x = static_cast<float>((A * nx + B * ny + C) / w);
        float y = static_cast<float>((D * nx + E * ny + F) / w);
        if (!std::isfinite(x) || !std::isfinite(y)) return false;
        if (first) out = { x, y, x, y };
        first = false;
        out.minX = std::min(out.minX, x);
        out.maxX = std::max(out.maxX, x);
        out.minY = std::min(out.minY, y);
        out.maxY = std::max(out.maxY, y);
    }
    return true;
}

class Batch {
    std::vector<Sprite> m_pending;
    std::vector<Vertex> m_vertices; // kept, to upload again after Android drops the GPU memory
    std::vector<Rect> m_boxes;
    std::vector<uint16_t> m_groups;
    std::vector<uint32_t> m_indices;
    bool m_moves = false;
    unsigned m_epoch = 0;
    Rect m_window;
    bool m_hasWindow = false;
    GLuint m_vbo = 0;
    GLuint m_ibo = 0;

public:
    int rebuilds = 0; // for the report

    void add(Sprite const& s) { m_pending.push_back(s); }
    size_t size() const { return m_boxes.size(); }
    size_t visible() const { return m_indices.size() / 6; }

    void finish() {
        std::stable_sort(m_pending.begin(), m_pending.end(), [](Sprite const& a, Sprite const& b) {
            return a.z < b.z;
        });
        m_vertices.reserve(m_pending.size() * 4);
        m_boxes.reserve(m_pending.size());
        for (auto const& s : m_pending) {
            Rect r { s.v[0].x, s.v[0].y, s.v[0].x, s.v[0].y };
            for (auto const& v : s.v) {
                r.minX = std::min(r.minX, v.x);
                r.maxX = std::max(r.maxX, v.x);
                r.minY = std::min(r.minY, v.y);
                r.maxY = std::max(r.maxY, v.y);
                m_vertices.push_back(v);
            }
            m_boxes.push_back(r);
            m_groups.push_back(s.v[0].flags / 4);
            m_moves = m_moves || m_groups.back() != 0;
        }
        std::vector<Sprite>().swap(m_pending);
    }

    void release(bool contextAlive) {
        if (contextAlive) {
            if (m_vbo) glDeleteBuffers(1, &m_vbo);
            if (m_ibo) glDeleteBuffers(1, &m_ibo);
        }
        m_vbo = m_ibo = 0;
        m_hasWindow = false;
    }

    // Leaves both buffers bound. Returns the number of indices to draw.
    int prepare(Rect const& view, Motion const& motion) {
        if (!m_vbo) {
            glGenBuffers(1, &m_vbo);
            glGenBuffers(1, &m_ibo);
            glBindBuffer(GL_ARRAY_BUFFER, m_vbo);
            glBufferData(GL_ARRAY_BUFFER, m_vertices.size() * sizeof(Vertex), m_vertices.data(), GL_STATIC_DRAW);
            m_hasWindow = false;
        }
        glBindBuffer(GL_ARRAY_BUFFER, m_vbo);
        glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, m_ibo);

        // Rebuild when the camera leaves the prepared area, zoomed in a lot, or groups moved far.
        // Between rebuilds a group can move two steps, so moving lists keep that much spare.
        float spare = m_moves ? kMoveStep * 2.f : 0.f;
        float margin = kMargin + spare;
        Rect needed { view.minX - spare, view.minY - spare, view.maxX + spare, view.maxY + spare };
        bool tooBig = m_hasWindow &&
            (m_window.maxX - m_window.minX) > 2.f * (view.maxX - view.minX + 2 * margin);
        bool moved = m_moves && m_epoch != motion.epoch;
        if (!m_hasWindow || tooBig || moved || !m_window.contains(needed)) {
            m_window = { view.minX - margin, view.minY - margin, view.maxX + margin, view.maxY + margin };
            m_hasWindow = true;
            m_epoch = motion.epoch;
            rebuilds++;
            m_indices.clear();
            for (size_t i = 0; i < m_boxes.size(); i++) {
                auto box = m_boxes[i];
                if (int g = m_groups[i]) {
                    float dx = motion.xy[g * 2], dy = motion.xy[g * 2 + 1];
                    box = { box.minX + dx, box.minY + dy, box.maxX + dx, box.maxY + dy };
                }
                if (!m_window.touches(box)) continue;
                uint32_t b = static_cast<uint32_t>(i * 4);
                m_indices.insert(m_indices.end(), { b, b + 1, b + 2, b + 3, b + 2, b + 1 });
            }
            glBufferData(
                GL_ELEMENT_ARRAY_BUFFER, m_indices.size() * sizeof(uint32_t),
                m_indices.empty() ? nullptr : m_indices.data(), GL_DYNAMIC_DRAW
            );
        }
        return static_cast<int>(m_indices.size());
    }
};

class Program {
    GLuint m_program = 0;
    GLuint m_palette = 0;
    GLint m_mvp = -1, m_edges = -1, m_alphaBlend = -1, m_tex = -1, m_pal = -1;
    bool m_failed = false;

    static GLuint compile(GLenum type, char const* source, std::string& error) {
        GLuint s = glCreateShader(type);
        glShaderSource(s, 1, &source, nullptr);
        glCompileShader(s);
        GLint ok = 0;
        glGetShaderiv(s, GL_COMPILE_STATUS, &ok);
        if (!ok) {
            char text[512] = {};
            glGetShaderInfoLog(s, sizeof(text) - 1, nullptr, text);
            error = text;
            glDeleteShader(s);
            return 0;
        }
        return s;
    }

public:
    std::string error;

    static bool supported(std::string& why) {
        GLint units = 0, combined = 0;
        glGetIntegerv(GL_MAX_VERTEX_TEXTURE_IMAGE_UNITS, &units);
        glGetIntegerv(GL_MAX_COMBINED_TEXTURE_IMAGE_UNITS, &combined);
        if (units < 1 || combined <= kPaletteUnit) {
            why = "no textures in vertex shaders";
            return false;
        }
        auto version = reinterpret_cast<char const*>(glGetString(GL_VERSION));
        auto ext = reinterpret_cast<char const*>(glGetString(GL_EXTENSIONS));
        bool es2 = !version || std::strstr(version, "OpenGL ES 2");
        if (es2 && !(ext && std::strstr(ext, "GL_OES_element_index_uint"))) {
            why = "no 32-bit indices";
            return false;
        }
        return true;
    }

    bool ready() {
        if (m_program) return true;
        if (m_failed) return false;

        static char const* vs = R"(
            attribute vec2 a_pos;
            attribute vec2 a_misc;
            attribute vec2 a_uv;
            attribute float a_center;
            uniform mat4 u_mvp;
            uniform vec2 u_edges;
            uniform float u_alphaBlend;
            uniform highp sampler2D u_palette;
            varying lowp vec4 v_color;
            varying highp vec2 v_uv;

            vec4 fetch(float index) {
                float row = floor(index / 256.0);
                return texture2DLod(u_palette, vec2((index - row * 256.0 + 0.5) / 256.0, (row + 0.5) / 48.0), 0.0);
            }
            float decode(vec4 t) {
                vec4 b = floor(t * 255.0 + 0.5);
                float negative = step(127.5, b.a);
                float n = b.r + b.g * 256.0 + b.b * 65536.0 + (b.a - 128.0 * negative) * 16777216.0;
                return (1.0 - 2.0 * negative) * n / 256.0;
            }
            void main() {
                float group = floor(a_misc.y / 4.0);
                float flags = a_misc.y - group * 4.0;
                float noFade = step(1.5, flags);
                float premultiplied = flags - 2.0 * noFade;
                vec2 offset = vec2(0.0);
                if (group > 0.5) {
                    offset = vec2(decode(fetch(4096.0 + group * 2.0)), decode(fetch(4097.0 + group * 2.0)));
                }
                vec4 color = fetch(a_misc.x);
                float center = a_center + offset.x;
                float edge = min(center - u_edges.x, u_edges.y - center) / 70.0;
                color.a *= max(noFade, clamp(edge, 0.0, 1.0));
                float alpha = color.a;
                color.rgb *= mix(1.0, alpha, premultiplied);
                v_color = color;
                v_uv = a_uv;
                gl_Position = u_mvp * vec4(a_pos + offset, 0.0, 1.0);
                // Fully transparent: collapse it outside the screen, so that the GPU
                // does not paint thousands of invisible sprites.
                if (alpha < 0.004 && premultiplied + u_alphaBlend > 0.5) gl_Position = vec4(2.0, 2.0, 2.0, 1.0);
            }
        )";
        static char const* fs = R"(
            #ifdef GL_FRAGMENT_PRECISION_HIGH
            precision highp float;
            #else
            precision mediump float;
            #endif
            uniform sampler2D u_texture;
            varying lowp vec4 v_color;
            #ifdef GL_FRAGMENT_PRECISION_HIGH
            varying highp vec2 v_uv;
            #else
            varying mediump vec2 v_uv;
            #endif
            void main() {
                gl_FragColor = v_color * texture2D(u_texture, v_uv);
            }
        )";

        GLuint v = compile(GL_VERTEX_SHADER, vs, error);
        GLuint f = v ? compile(GL_FRAGMENT_SHADER, fs, error) : 0;
        if (f) {
            m_program = glCreateProgram();
            glAttachShader(m_program, v);
            glAttachShader(m_program, f);
            glBindAttribLocation(m_program, 0, "a_pos");
            glBindAttribLocation(m_program, 1, "a_misc");
            glBindAttribLocation(m_program, 2, "a_uv");
            glBindAttribLocation(m_program, 3, "a_center");
            glLinkProgram(m_program);
            GLint ok = 0;
            glGetProgramiv(m_program, GL_LINK_STATUS, &ok);
            if (!ok) {
                error = "link failed";
                glDeleteProgram(m_program);
                m_program = 0;
            }
        }
        if (v) glDeleteShader(v);
        if (f) glDeleteShader(f);
        if (!m_program) {
            m_failed = true;
            return false;
        }
        m_mvp = glGetUniformLocation(m_program, "u_mvp");
        m_edges = glGetUniformLocation(m_program, "u_edges");
        m_alphaBlend = glGetUniformLocation(m_program, "u_alphaBlend");
        m_tex = glGetUniformLocation(m_program, "u_texture");
        m_pal = glGetUniformLocation(m_program, "u_palette");

        glGenTextures(1, &m_palette);
        glActiveTexture(GL_TEXTURE0 + kPaletteUnit);
        glBindTexture(GL_TEXTURE_2D, m_palette);
        glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, kPaletteWidth, kTextureHeight, 0, GL_RGBA, GL_UNSIGNED_BYTE, nullptr);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
        glActiveTexture(GL_TEXTURE0);
        return true;
    }

    GLuint id() const { return m_program; }

    // rgba: kPaletteSize colors, then two encoded numbers per group.
    void upload(uint8_t const* rgba, int colors, int groups) {
        auto rowsFor = [](int n) { return (n + kPaletteWidth - 1) / kPaletteWidth; };
        int rows = std::min(rowsFor(colors), kPaletteHeight);
        int groupRows = std::min(rowsFor(groups * 2), kGroupRows);
        if (rows < 1) return;
        glActiveTexture(GL_TEXTURE0 + kPaletteUnit);
        glBindTexture(GL_TEXTURE_2D, m_palette);
        glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, kPaletteWidth, rows, GL_RGBA, GL_UNSIGNED_BYTE, rgba);
        if (groups > 1) {
            glTexSubImage2D(
                GL_TEXTURE_2D, 0, 0, kPaletteHeight, kPaletteWidth, groupRows,
                GL_RGBA, GL_UNSIGNED_BYTE, rgba + kPaletteSize * 4
            );
        }
        glActiveTexture(GL_TEXTURE0);
    }

    // The caller has bound: program, sprite sheet on unit 0, blending, attributes 0-2 enabled.
    void draw(Batch& batch, float const* mvp, Rect const& view, Motion const& motion, bool alphaBlend) {
        int count = batch.prepare(view, motion);
        if (count > 0) {
            glActiveTexture(GL_TEXTURE0 + kPaletteUnit);
            glBindTexture(GL_TEXTURE_2D, m_palette);
            glActiveTexture(GL_TEXTURE0);
            glUniformMatrix4fv(m_mvp, 1, GL_FALSE, mvp);
            glUniform2f(m_edges, view.minX, view.maxX);
            glUniform1f(m_alphaBlend, alphaBlend ? 1.f : 0.f);
            glUniform1i(m_tex, 0);
            glUniform1i(m_pal, kPaletteUnit);
            auto at = [](size_t o) { return reinterpret_cast<void const*>(o); };
            glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, sizeof(Vertex), at(offsetof(Vertex, x)));
            glVertexAttribPointer(1, 2, GL_UNSIGNED_SHORT, GL_FALSE, sizeof(Vertex), at(offsetof(Vertex, palette)));
            glVertexAttribPointer(2, 2, GL_UNSIGNED_SHORT, GL_TRUE, sizeof(Vertex), at(offsetof(Vertex, u)));
            glVertexAttribPointer(3, 1, GL_FLOAT, GL_FALSE, sizeof(Vertex), at(offsetof(Vertex, centerX)));
            glEnableVertexAttribArray(3);
            glDrawElements(GL_TRIANGLES, count, GL_UNSIGNED_INT, nullptr);
            glDisableVertexAttribArray(3); // the game does not know about this one
        }
        glBindBuffer(GL_ARRAY_BUFFER, 0);
        glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, 0);
    }

    void release(bool contextAlive) {
        if (contextAlive) {
            if (m_program) glDeleteProgram(m_program);
            if (m_palette) glDeleteTextures(1, &m_palette);
        }
        m_program = m_palette = 0;
    }
};

} // namespace gpu
