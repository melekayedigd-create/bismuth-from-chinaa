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
constexpr int kPaletteUnit = 7;
constexpr float kMargin = 300.f;     // extra area kept ready around the screen
constexpr float kFadeDistance = 70.f; // edge fade length, in level units

struct Vertex {
    float x, y;
    float centerX, palette, flags; // flags: 1 = premultiplied, 2 = no edge fade
    float u, v;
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
        if (std::abs(w) < 1e-20) return false;
        float x = static_cast<float>((A * nx + B * ny + C) / w);
        float y = static_cast<float>((D * nx + E * ny + F) / w);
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
    std::vector<uint32_t> m_indices;
    Rect m_window;
    bool m_hasWindow = false;
    GLuint m_vbo = 0;
    GLuint m_ibo = 0;

public:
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
    int prepare(Rect const& view) {
        if (!m_vbo) {
            glGenBuffers(1, &m_vbo);
            glGenBuffers(1, &m_ibo);
            glBindBuffer(GL_ARRAY_BUFFER, m_vbo);
            glBufferData(GL_ARRAY_BUFFER, m_vertices.size() * sizeof(Vertex), m_vertices.data(), GL_STATIC_DRAW);
            m_hasWindow = false;
        }
        glBindBuffer(GL_ARRAY_BUFFER, m_vbo);
        glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, m_ibo);

        // Rebuild when the camera leaves the prepared area, or zoomed in a lot.
        bool tooBig = m_hasWindow &&
            (m_window.maxX - m_window.minX) > 2.f * (view.maxX - view.minX + 2 * kMargin);
        if (!m_hasWindow || tooBig || !m_window.contains(view)) {
            m_window = { view.minX - kMargin, view.minY - kMargin, view.maxX + kMargin, view.maxY + kMargin };
            m_hasWindow = true;
            m_indices.clear();
            for (size_t i = 0; i < m_boxes.size(); i++) {
                if (!m_window.touches(m_boxes[i])) continue;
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
    GLint m_mvp = -1, m_edges = -1, m_tex = -1, m_pal = -1;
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
            attribute vec3 a_misc;
            attribute vec2 a_uv;
            uniform mat4 u_mvp;
            uniform vec2 u_edges;
            uniform highp sampler2D u_palette;
            varying lowp vec4 v_color;
            varying highp vec2 v_uv;
            void main() {
                float row = floor(a_misc.y / 256.0);
                vec2 at = vec2((a_misc.y - row * 256.0 + 0.5) / 256.0, (row + 0.5) / 16.0);
                vec4 color = texture2DLod(u_palette, at, 0.0);
                float noFade = step(1.5, a_misc.z);
                float premultiplied = a_misc.z - 2.0 * noFade;
                float edge = min(a_misc.x - u_edges.x, u_edges.y - a_misc.x) / 70.0;
                color.a *= max(noFade, clamp(edge, 0.0, 1.0));
                color.rgb *= mix(1.0, color.a, premultiplied);
                v_color = color;
                v_uv = a_uv;
                gl_Position = u_mvp * vec4(a_pos, 0.0, 1.0);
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
        m_tex = glGetUniformLocation(m_program, "u_texture");
        m_pal = glGetUniformLocation(m_program, "u_palette");

        glGenTextures(1, &m_palette);
        glActiveTexture(GL_TEXTURE0 + kPaletteUnit);
        glBindTexture(GL_TEXTURE_2D, m_palette);
        glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, kPaletteWidth, kPaletteHeight, 0, GL_RGBA, GL_UNSIGNED_BYTE, nullptr);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
        glActiveTexture(GL_TEXTURE0);
        return true;
    }

    GLuint id() const { return m_program; }

    // rgba must hold kPaletteSize entries.
    void uploadPalette(uint8_t const* rgba, int count) {
        int rows = std::min((count + kPaletteWidth - 1) / kPaletteWidth, kPaletteHeight);
        if (rows < 1) return;
        glActiveTexture(GL_TEXTURE0 + kPaletteUnit);
        glBindTexture(GL_TEXTURE_2D, m_palette);
        glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, kPaletteWidth, rows, GL_RGBA, GL_UNSIGNED_BYTE, rgba);
        glActiveTexture(GL_TEXTURE0);
    }

    // The caller has bound: program, sprite sheet on unit 0, blending, attributes 0-2 enabled.
    void draw(Batch& batch, float const* mvp, Rect const& view) {
        int count = batch.prepare(view);
        if (count > 0) {
            glActiveTexture(GL_TEXTURE0 + kPaletteUnit);
            glBindTexture(GL_TEXTURE_2D, m_palette);
            glActiveTexture(GL_TEXTURE0);
            glUniformMatrix4fv(m_mvp, 1, GL_FALSE, mvp);
            glUniform2f(m_edges, view.minX, view.maxX);
            glUniform1i(m_tex, 0);
            glUniform1i(m_pal, kPaletteUnit);
            auto at = [](size_t o) { return reinterpret_cast<void const*>(o); };
            glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, sizeof(Vertex), at(offsetof(Vertex, x)));
            glVertexAttribPointer(1, 3, GL_FLOAT, GL_FALSE, sizeof(Vertex), at(offsetof(Vertex, centerX)));
            glVertexAttribPointer(2, 2, GL_FLOAT, GL_FALSE, sizeof(Vertex), at(offsetof(Vertex, u)));
            glDrawElements(GL_TRIANGLES, count, GL_UNSIGNED_INT, nullptr);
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
