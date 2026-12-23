// TurboDash Extreme - as much FPS as possible on Android 64-bit.
// Only changes what is drawn: physics, hitboxes and triggers are never touched.
// The GPU object renderer is in GpuObjects.cpp and GpuCore.hpp.

#include <Geode/Geode.hpp>
#include <Geode/modify/AppDelegate.hpp>
#include <Geode/modify/CCCircleWave.hpp>
#include <Geode/modify/CCDisplayLinkDirector.hpp>
#include <Geode/modify/CCParticleSystem.hpp>
#include <Geode/modify/CCParticleSystemQuad.hpp>
#include <Geode/modify/GameObject.hpp>
#include <Geode/modify/GJBaseGameLayer.hpp>
#include <Geode/modify/LevelEditorLayer.hpp>
#include <Geode/modify/PlayLayer.hpp>
#include <Geode/modify/ShaderLayer.hpp>

#include "GpuObjects.hpp"
#include "GuestSave.hpp"
#include "Speed.hpp"

#include <algorithm>
#include <chrono>
#include <cmath>

using namespace geode::prelude;

#ifndef GL_DEPTH24_STENCIL8_OES
#define GL_DEPTH24_STENCIL8_OES 0x88F0
#endif

// ------------------------------------------------------------ settings

struct Config {
    bool autoQuality = true;
    float minResolution = 0.5f;
    bool lowDetail = false;
    bool counter = true;
    bool gpuObjects = true;
    bool gpuMoving = true;
    bool gpuBlocks = true;
};

static Config g_cfg;

// True only while a level is being played. The editor always turns it off,
// so a level you are building is never changed or saved differently.
static bool g_inLevel = false;

// Low detail only where the creator offers it. Elsewhere, skipping High Detail objects
// could remove something that matters for gameplay, which would be unfair.
static bool g_levelHasLowDetail = false;

static void loadConfig() {
    auto mod = Mod::get();
    Config c;
    c.autoQuality = mod->getSettingValue<bool>("auto-quality");
    c.minResolution = std::clamp(mod->getSettingValue<int64_t>("min-resolution") / 100.f, 0.3f, 1.f);
    c.lowDetail = mod->getSettingValue<bool>("low-detail");
    c.counter = mod->getSettingValue<bool>("counter");
    c.gpuObjects = mod->getSettingValue<bool>("gpu-objects");
    c.gpuMoving = mod->getSettingValue<bool>("gpu-moving");
    c.gpuBlocks = mod->getSettingValue<bool>("gpu-blocks");
    g_cfg = c;
}

$on_mod(Loaded) {
    loadConfig();
    listenForAllSettingChanges([](std::string_view, std::shared_ptr<SettingV3>) {
        loadConfig();
    });
}

// ------------------------------------------------------------ how fast without the 60 cap?

// A few times per second one frame is measured alone: first wait until the GPU is empty,
// then time the CPU work, then time how long the GPU needs to finish. The slower of the two
// decides the frame rate, because they normally work at the same time.
namespace uncapped {
    static float cpuMs = 0.f;
    static float gpuMs = 0.f;
    static int frame = 0;

    static void waitForGpu() {
        uint8_t pixel[4];
        glReadPixels(0, 0, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, pixel); // forces a real finish
    }

    static void reset() {
        cpuMs = gpuMs = 0.f;
    }

    static std::string text() {
        float slowest = std::max(cpuMs, gpuMs);
        if (slowest <= 0.f) return "";
        return fmt::format(
            "   ~{:.0f} without cap (CPU {:.1f} ms, GPU {:.1f} ms)", 1000.f / slowest, cpuMs, gpuMs
        );
    }
}

// ------------------------------------------------------------ automatic quality

// Everything looks normal while the tablet keeps up. Only what is really too slow is reduced,
// one step at a time, and it comes back when there is room again.
namespace quality {
    static int gpuStep = 0; // resolution, then shaders and middleground
    static int cpuStep = 0; // particles and pulses
    static int calm = 0;
    static int wait = 0;

    static constexpr int kGpuSteps = 6;
    static constexpr int kCpuSteps = 2;
    static constexpr float kTooSlow = 14.f; // ms, a 60 FPS frame is 16.7
    static constexpr float kRoom = 10.f;

    static float scaleAt(int step) {
        static float const scales[] = { 1.f, 0.88f, 0.76f, 0.65f, 0.55f, 0.5f, 0.5f };
        return std::max(scales[step], g_cfg.minResolution);
    }
    static float resolution() { return g_cfg.autoQuality ? scaleAt(gpuStep) : 1.f; }
    static bool noShaders() { return g_cfg.autoQuality && gpuStep >= kGpuSteps; }
    static float particles() {
        if (!g_cfg.autoQuality) return 1.f;
        return cpuStep == 0 ? 1.f : cpuStep == 1 ? 0.4f : 0.f;
    }

    static void sample(float cpu, float gpu) {
        if (!g_cfg.autoQuality) return;
        if (wait > 0) { // let the last change settle first
            wait--;
            return;
        }
        if (gpu > kTooSlow && gpuStep < kGpuSteps) {
            gpuStep++;
            wait = 2;
            calm = 0;
        }
        else if (cpu > kTooSlow && cpuStep < kCpuSteps) {
            cpuStep++;
            wait = 2;
            calm = 0;
        }
        else if (gpu < kRoom && cpu < kRoom) {
            if (++calm < 12) return; // about 4 seconds
            calm = 0;
            if (cpuStep > 0) {
                cpuStep--;
            }
            else if (gpuStep > 0) {
                float grow = scaleAt(gpuStep - 1) / scaleAt(gpuStep);
                bool shadersReturn = gpuStep == kGpuSteps;
                if (gpu * grow * grow < kRoom && (!shadersReturn || gpu < kRoom / 2)) gpuStep--;
            }
        }
        else {
            calm = 0;
        }
    }

    static std::string text() {
        if (!g_cfg.autoQuality) return "";
        return fmt::format(
            "\nQuality {:.0f}%  particles {:.0f}%{}", resolution() * 100, particles() * 100,
            noShaders() ? "  shaders off" : ""
        );
    }
}

class $modify(TDDirector, CCDisplayLinkDirector) {
    void mainLoop() {
        if (!g_inLevel) {
            CCDisplayLinkDirector::mainLoop();
            return;
        }
        using clock = std::chrono::steady_clock;
        auto ms = [](clock::duration d) {
            return std::chrono::duration<float, std::milli>(d).count();
        };
        bool measure = (g_cfg.counter || g_cfg.autoQuality) && ++uncapped::frame % 20 == 0;
        if (measure) {
            glClear(GL_COLOR_BUFFER_BIT); // also makes Android hand over the next screen buffer now
            uncapped::waitForGpu();
        }
        auto start = clock::now();
        CCDisplayLinkDirector::mainLoop();
        auto cpuDone = clock::now();
        speed::frameWork(std::chrono::duration_cast<std::chrono::nanoseconds>(cpuDone - start).count());
        if (!measure) return;

        uncapped::waitForGpu();
        float cpu = ms(cpuDone - start);
        float gpu = ms(clock::now() - cpuDone);
        auto blend = [](float& value, float now) {
            value = value <= 0.f ? now : value * 0.7f + now * 0.3f;
        };
        blend(uncapped::cpuMs, cpu);
        blend(uncapped::gpuMs, gpu);
        quality::sample(uncapped::cpuMs, uncapped::gpuMs);
    }
};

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
        g_levelHasLowDetail = level && level->m_lowDetailMode;
        uncapped::reset();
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
            gpuobjects::capture(this, g_cfg.gpuMoving, g_cfg.gpuBlocks);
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

        if (!g_cfg.counter) {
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
            text += uncapped::text() + quality::text();
            f->shown += f->total;
            // Full report for the first 10 seconds, so it can be captured in a screenshot.
            if (f->shown < 10.f && !gpuobjects::report().empty()) {
                text += "\n" + gpuobjects::report();
            }
            else {
                text += gpuobjects::shortReport();
            }
            if (guest::active()) text += "\nGuest save";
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

        glDisable(GL_DITHER);
        if (quality::resolution() < 0.995f &&
            g_target.render(quality::resolution(), [this] { GJBaseGameLayer::visit(); })) {
            return;
        }
        GJBaseGameLayer::visit();
    }
};

// ------------------------------------------------------------ shaders

class $modify(TDShaderLayer, ShaderLayer) {
    void visit() {
        if (g_inLevel && quality::noShaders()) {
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
            values, present, layer, lowDetail || (g_inLevel && g_levelHasLowDetail && g_cfg.lowDetail)
        );
    }

};

// ------------------------------------------------------------ particles and pulses

class $modify(TDParticles, CCParticleSystem) {
    void update(float dt) {
        float amount = g_inLevel ? quality::particles() : 1.f;
        if (amount >= 0.995f) {
            CCParticleSystem::update(dt);
            return;
        }
        // A finished system can delete itself during update: keep it alive until we are done.
        Ref<CCParticleSystem> keep = this;
        float rate = m_fEmissionRate;
        m_fEmissionRate = rate * amount; // for this step only, so the game's own value stays right
        CCParticleSystem::update(dt);
        m_fEmissionRate = rate;
    }
};

class $modify(TDParticlesQuad, CCParticleSystemQuad) {
    void draw() {
        // The game still sends a draw call for systems with nothing alive.
        if (g_inLevel && m_uParticleCount == 0) return;
        CCParticleSystemQuad::draw();
    }
};

class $modify(TDCircleWave, CCCircleWave) {
    void draw() {
        if (g_inLevel && quality::particles() <= 0.f) return;
        CCCircleWave::draw();
    }
};
