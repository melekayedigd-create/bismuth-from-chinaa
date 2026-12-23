// TurboDash - higher FPS on Android 64-bit.
// Only changes what is drawn: physics, hitboxes and triggers are never touched.
// The GPU object renderer is in GpuObjects.cpp and GpuCore.hpp.

#include <Geode/Geode.hpp>
#include <Geode/modify/AppDelegate.hpp>
#include <Geode/modify/CCParticleSystem.hpp>
#include <Geode/modify/CCParticleSystemQuad.hpp>
#include <Geode/modify/GameObject.hpp>
#include <Geode/modify/GJBaseGameLayer.hpp>
#include <Geode/modify/LevelEditorLayer.hpp>
#include <Geode/modify/PlayLayer.hpp>
#include <Geode/modify/ShaderLayer.hpp>

#include "GpuObjects.hpp"

#include <algorithm>
#include <chrono>
#include <cmath>

using namespace geode::prelude;

#ifndef GL_DEPTH24_STENCIL8_OES
#define GL_DEPTH24_STENCIL8_OES 0x88F0
#endif

// ------------------------------------------------------------ settings

struct Config {
    float resolution = 1.f; // 0.4 - 1.0
    float particles = 1.f;  // 0.0 - 1.0
    bool skipEmpty = false;
    bool noGlow = false;
    bool noShaders = false;
    bool lowDetail = false;
    bool showFps = false;
    bool gpuObjects = false;
};

static Config g_cfg;

// True only while a level is being played. The editor always turns it off,
// so a level you are building is never changed or saved differently.
static bool g_inLevel = false;

static void loadConfig() {
    auto mod = Mod::get();
    auto preset = mod->getSettingValue<std::string>("preset");
    Config c;

    if (preset == "Quality") {
        c.skipEmpty = true;
        c.particles = 0.8f;
    }
    else if (preset == "Balanced") {
        c.skipEmpty = true;
        c.particles = 0.5f;
        c.noGlow = true;
        c.lowDetail = true;
    }
    else if (preset == "Max FPS") {
        c.skipEmpty = true;
        c.particles = 0.f;
        c.noGlow = true;
        c.lowDetail = true;
        c.noShaders = true;
        c.resolution = 0.65f;
    }
    else if (preset == "Custom") {
        c.skipEmpty = true;
        c.particles = mod->getSettingValue<int64_t>("particles") / 100.f;
        c.resolution = mod->getSettingValue<int64_t>("resolution") / 100.f;
        c.noGlow = mod->getSettingValue<bool>("no-glow");
        c.noShaders = mod->getSettingValue<bool>("no-shaders");
        c.lowDetail = mod->getSettingValue<bool>("low-detail");
    }

    c.particles = std::clamp(c.particles, 0.f, 1.f);
    c.resolution = std::clamp(c.resolution, 0.4f, 1.f);
    c.showFps = mod->getSettingValue<bool>("show-fps");
    c.gpuObjects = mod->getSettingValue<bool>("gpu-objects");
    g_cfg = c;
}

$on_mod(Loaded) {
    loadConfig();
    listenForAllSettingChanges([](std::string_view, std::shared_ptr<SettingV3>) {
        loadConfig();
    });
}

// ------------------------------------------------------------ small render target

class LowResTarget {
    GLuint m_fbo = 0;
    GLuint m_tex = 0;
    GLuint m_depth = 0;
    int m_w = 0;
    int m_h = 0;
    bool m_failed = false;

    bool create(int w, int h) {
        GLint oldRb = 0;
        glGetIntegerv(GL_RENDERBUFFER_BINDING, &oldRb);

        glGenTextures(1, &m_tex);
        ccGLBindTexture2D(m_tex);
        glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, w, h, 0, GL_RGBA, GL_UNSIGNED_BYTE, nullptr);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);

        // Clipping nodes need a stencil buffer.
        glGenRenderbuffers(1, &m_depth);
        glBindRenderbuffer(GL_RENDERBUFFER, m_depth);
        glRenderbufferStorage(GL_RENDERBUFFER, GL_DEPTH24_STENCIL8_OES, w, h);
        glBindRenderbuffer(GL_RENDERBUFFER, oldRb);

        glGenFramebuffers(1, &m_fbo);
        glBindFramebuffer(GL_FRAMEBUFFER, m_fbo);
        glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, m_tex, 0);
        glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_DEPTH_ATTACHMENT, GL_RENDERBUFFER, m_depth);
        glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_STENCIL_ATTACHMENT, GL_RENDERBUFFER, m_depth);
        bool ok = glCheckFramebufferStatus(GL_FRAMEBUFFER) == GL_FRAMEBUFFER_COMPLETE;
        glBindFramebuffer(GL_FRAMEBUFFER, 0);

        m_w = w;
        m_h = h;
        return ok;
    }

public:
    void destroy() {
        if (m_fbo) glDeleteFramebuffers(1, &m_fbo);
        if (m_depth) glDeleteRenderbuffers(1, &m_depth);
        if (m_tex) ccGLDeleteTexture(m_tex);
        this->forget();
    }

    // Android can throw away all GPU objects in the background. After that the
    // old numbers may belong to something else, so they must not be deleted.
    void forget() {
        m_fbo = m_tex = m_depth = 0;
        m_w = m_h = 0;
    }

    // Returns false if nothing was drawn and the normal path should be used.
    template <class Draw>
    bool render(float scale, Draw&& draw) {
        if (m_failed) return false;

        auto director = CCDirector::sharedDirector();
        auto view = director->getOpenGLView();
        if (!view) return false;

        // Another mod is already drawing into its own target: stay out of it.
        GLint current = 0;
        glGetIntegerv(GL_FRAMEBUFFER_BINDING, &current);
        if (current != 0) return false;

        auto frame = view->getFrameSize();
        int fullW = static_cast<int>(frame.width);
        int fullH = static_cast<int>(frame.height);
        int w = static_cast<int>(std::lround(fullW * scale));
        int h = static_cast<int>(std::lround(fullH * scale));
        if (w < 16 || h < 16) return false;

        if (!m_fbo || w != m_w || h != m_h) {
            this->destroy();
            if (!this->create(w, h)) {
                this->destroy();
                m_failed = true;
                log::warn("Low resolution target is not supported on this GPU");
                return false;
            }
        }

        // Scale the view too, so that shaders and clipping inside the level
        // go back to the small viewport and not to the full one.
        auto oldRect = view->m_obViewPortRect;
        float oldX = view->m_fScaleX;
        float oldY = view->m_fScaleY;
        float sx = static_cast<float>(w) / fullW;
        float sy = static_cast<float>(h) / fullH;
        view->m_fScaleX = oldX * sx;
        view->m_fScaleY = oldY * sy;
        view->m_obViewPortRect = CCRect(
            oldRect.origin.x * sx, oldRect.origin.y * sy,
            oldRect.size.width * sx, oldRect.size.height * sy
        );

        glBindFramebuffer(GL_FRAMEBUFFER, m_fbo);
        director->setViewport();
        glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT | GL_STENCIL_BUFFER_BIT);

        draw();

        view->m_fScaleX = oldX;
        view->m_fScaleY = oldY;
        view->m_obViewPortRect = oldRect;

        glBindFramebuffer(GL_FRAMEBUFFER, 0);
        glViewport(0, 0, fullW, fullH);
        this->blit();
        director->setViewport();
        return true;
    }

private:
    void blit() {
        static const GLfloat pos[] = { -1, -1, 1, -1, -1, 1, 1, 1 };
        static const GLfloat uv[] = { 0, 0, 1, 0, 0, 1, 1, 1 };

        kmGLMatrixMode(KM_GL_PROJECTION);
        kmGLPushMatrix();
        kmGLLoadIdentity();
        kmGLMatrixMode(KM_GL_MODELVIEW);
        kmGLPushMatrix();
        kmGLLoadIdentity();

        auto shader = CCShaderCache::sharedShaderCache()->programForKey(kCCShader_PositionTexture);
        shader->use();
        shader->setUniformsForBuiltins();

        ccGLBlendFunc(GL_ONE, GL_ZERO);
        ccGLBindTexture2D(m_tex);
        glBindBuffer(GL_ARRAY_BUFFER, 0);
        ccGLEnableVertexAttribs(kCCVertexAttribFlag_Position | kCCVertexAttribFlag_TexCoords);
        glVertexAttribPointer(kCCVertexAttrib_Position, 2, GL_FLOAT, GL_FALSE, 0, pos);
        glVertexAttribPointer(kCCVertexAttrib_TexCoords, 2, GL_FLOAT, GL_FALSE, 0, uv);
        glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);

        kmGLMatrixMode(KM_GL_PROJECTION);
        kmGLPopMatrix();
        kmGLMatrixMode(KM_GL_MODELVIEW);
        kmGLPopMatrix();
    }
};

static LowResTarget g_target;

class $modify(TDAppDelegate, AppDelegate) {
    void applicationDidEnterBackground() {
        g_target.destroy();
        gpuobjects::contextLost(true);
        AppDelegate::applicationDidEnterBackground();
    }

    void applicationWillEnterForeground() {
        g_target.forget();
        gpuobjects::contextLost(false);
        AppDelegate::applicationWillEnterForeground();
    }
};

// ------------------------------------------------------------ level start / end

class $modify(TDPlayLayer, PlayLayer) {
    // Destroyed together with the level: the safe moment to free the GPU copy.
    struct Fields {
        PlayLayer* captured = nullptr;
        ~Fields() {
            if (captured) gpuobjects::clear(captured);
        }
    };

    bool init(GJGameLevel* level, bool dontCreateObjects) {
        gpuobjects::clear(nullptr);
        g_inLevel = true;
        if (!PlayLayer::init(level, dontCreateObjects)) {
            g_inLevel = false;
            return false;
        }
        return true;
    }

    void setupHasCompleted() {
        PlayLayer::setupHasCompleted();
        if (g_cfg.gpuObjects) {
            m_fields->captured = this;
            gpuobjects::capture(this);
        }
    }

    void onQuit() {
        g_inLevel = false;
        PlayLayer::onQuit();
        g_target.destroy();
    }
};

class $modify(TDEditorLayer, LevelEditorLayer) {
    bool init(GJGameLevel* level, bool noUI) {
        g_inLevel = false;
        return LevelEditorLayer::init(level, noUI);
    }
};

// ------------------------------------------------------------ drawing + FPS counter

class $modify(TDGameLayer, GJBaseGameLayer) {
    struct Fields {
        CCLabelBMFont* label = nullptr;
        std::chrono::steady_clock::time_point last{};
        float total = 0.f;
        float worst = 0.f;
        int frames = 0;
        float shown = 0.f;
    };

    void updateCounter() {
        auto f = m_fields.self();

        if (!g_cfg.showFps) {
            if (f->label) f->label->setVisible(false);
            f->last = {};
            return;
        }

        if (!f->label) {
            f->label = CCLabelBMFont::create("FPS", "bigFont.fnt");
            if (!f->label) return;
            f->label->setScale(0.3f);
            f->label->setOpacity(170);
            f->label->setAnchorPoint({ 0.f, 0.f });
            f->label->setPosition({ 4.f, 3.f });
            f->label->setID("fps-label"_spr);
            this->addChild(f->label, 10000);
        }
        f->label->setVisible(true);

        auto now = std::chrono::steady_clock::now();
        if (f->last.time_since_epoch().count() != 0) {
            float dt = std::chrono::duration<float>(now - f->last).count();
            f->total += dt;
            f->worst = std::max(f->worst, dt);
            f->frames++;
        }
        f->last = now;

        if (f->total >= 0.5f) {
            auto text = fmt::format(
                "{:.0f} FPS   slowest {:.0f} ms", f->frames / f->total, f->worst * 1000.f
            );
            f->shown += f->total;
            // Full report for the first 10 seconds, so it can be captured in a screenshot.
            if (f->shown < 10.f && !gpuobjects::report().empty()) {
                text += "\n" + gpuobjects::report();
            }
            else {
                text += gpuobjects::shortReport();
            }
            f->label->setString(text.c_str());
            f->total = 0.f;
            f->worst = 0.f;
            f->frames = 0;
        }
    }

    void visit() {
        gpuobjects::newFrame(this);
        if (!g_inLevel) {
            GJBaseGameLayer::visit();
            return;
        }

        this->updateCounter();

        if (g_cfg.resolution < 0.995f &&
            g_target.render(g_cfg.resolution, [this] { GJBaseGameLayer::visit(); })) {
            return;
        }
        GJBaseGameLayer::visit();
    }
};

// ------------------------------------------------------------ shaders

class $modify(TDShaderLayer, ShaderLayer) {
    void visit() {
        if (g_inLevel && g_cfg.noShaders) {
            // Draw the children directly, without the off-screen shader pass.
            CCNode::visit();
            return;
        }
        ShaderLayer::visit();
    }
};

// ------------------------------------------------------------ objects

class $modify(TDGameObject, GameObject) {
    static GameObject* objectFromVector(
        std::vector<std::string>& values, std::vector<void*>& present, GJBaseGameLayer* layer, bool lowDetail
    ) {
        return GameObject::objectFromVector(
            values, present, layer, lowDetail || (g_inLevel && g_cfg.lowDetail)
        );
    }

    void addGlow(std::string frame) {
        bool remove = g_inLevel && g_cfg.noGlow;
        if (remove) m_hasNoGlow = true;
        GameObject::addGlow(frame);
        if (remove && m_glowSprite) m_glowSprite->setVisible(false);
    }
};

// ------------------------------------------------------------ particles

class $modify(TDParticles, CCParticleSystem) {
    void update(float dt) {
        if (!g_inLevel || g_cfg.particles >= 0.995f) {
            CCParticleSystem::update(dt);
            return;
        }
        // A finished system can delete itself during update: keep it alive until we are done.
        Ref<CCParticleSystem> keep = this;
        // Lower the rate for this step only, so the game's own value stays right.
        float rate = m_fEmissionRate;
        m_fEmissionRate = rate * g_cfg.particles;
        CCParticleSystem::update(dt);
        m_fEmissionRate = rate;
    }
};

class $modify(TDParticlesQuad, CCParticleSystemQuad) {
    void draw() {
        // The game still sends a draw call for systems with nothing alive.
        if (g_inLevel && g_cfg.skipEmpty && m_uParticleCount == 0) return;
        CCParticleSystemQuad::draw();
    }
};
