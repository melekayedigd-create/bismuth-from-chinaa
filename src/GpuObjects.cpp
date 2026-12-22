// Moves decoration that never changes place out of Geometry Dash's own drawing
// and into GPU memory. Everything that can move, toggle, animate or touch the
// player stays with the game, so gameplay cannot change.

#include "GpuObjects.hpp"

#include <Geode/modify/CCSpriteBatchNode.hpp>
#include <Geode/modify/GJBaseGameLayer.hpp>
#include <Geode/modify/GameObject.hpp>

#include <array>
#include <bitset>
#include <cstdlib>
#include <map>
#include <memory>
#include <tuple>
#include <typeinfo>
#include <unordered_map>
#include <unordered_set>

using namespace geode::prelude;

#include "GpuCore.hpp"

namespace {

enum class Paint { Main, Detail, MainBlack, DetailBlack, Glow };

struct PaletteEntry {
    Paint paint;
    int channel;
    GameObject* sample; // any object using this color: the game computes it for us
};

struct State {
    PlayLayer* owner = nullptr;
    std::unordered_map<CCSpriteBatchNode*, std::unique_ptr<gpu::Batch>> batches;
    std::unordered_set<GameObject*> captured;
    std::vector<PaletteEntry> palette;
    std::vector<uint8_t> pixels;
    gpu::Program program;
    int total = 0;
    int drawn = 0;
    int drawnLast = 0;
    bool capturing = false;
    std::string report;
};

State g;

using ColorKey = std::tuple<int, int, bool, float, float, float, bool, bool, float>;
using Groups = std::bitset<10000>;

// ---------------------------------------------------------------- groups used by triggers

// Reads every number in a trigger that could be a group. Marking too many groups
// only means fewer objects on the GPU. Missing one would freeze a moving object,
// so in doubt a number counts as a group.
void collectGroups(std::string const& save, Groups& used) {
    static std::unordered_set<int> const notGroups = {
        1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 20, 21, 22, 23, 24, 25, 28, 29, 30, 31, 32, 35,
        41, 42, 43, 44, 45, 46, 47, 57, 61, 85, 96, 103, 128, 129, 155
    };
    size_t at = 0;
    while (at < save.size()) {
        size_t keyEnd = save.find(',', at);
        if (keyEnd == std::string::npos) break;
        size_t end = save.find(',', keyEnd + 1);
        if (end == std::string::npos) end = save.size();

        int key = std::atoi(save.c_str() + at);
        if (!notGroups.contains(key)) {
            int number = -1;
            for (size_t i = keyEnd + 1; i <= end; i++) {
                char c = i < end ? save[i] : ',';
                if (c >= '0' && c <= '9') {
                    number = std::min((number < 0 ? 0 : number) * 10 + (c - '0'), 100000);
                }
                else {
                    if (number > 0 && number < 10000) used.set(number);
                    number = -1;
                }
            }
        }
        at = end + 1;
    }
}

// ---------------------------------------------------------------- which objects are safe

char const* reasonToSkip(GameObject* o, Groups const& used) {
    if (std::strcmp(typeid(*o).name(), typeid(GameObject).name()) != 0) return "special";
    if (o->m_isTrigger || o->m_isUIObject || o->m_isHide || o->m_isInvisible) return "special";
    if (o->m_objectType != GameObjectType::Decoration && !o->m_isNoTouch) return "solid";
    if (o->m_hasAnimatedChild || o->m_usesAudioScale) return "animated";
    if (o->m_hasParticles || o->m_particle) return "particles";
    if (o->m_hasGroupParent || o->m_hasAreaParent) return "grouped";
    if (o->m_isDisabled || o->m_isGroupDisabled) return "grouped";
    if (o->m_groups) {
        for (int i = 0; i < o->m_groupCount && i < 10; i++) {
            int id = (*o->m_groups)[i];
            if (id > 0 && id < 10000 && used.test(id)) return "grouped";
        }
    }
    return nullptr;
}

// ---------------------------------------------------------------- reading sprites

struct Piece {
    CCSpriteBatchNode* batch;
    gpu::Sprite sprite;
    Paint paint;
};

bool readSprite(
    GameObject* o, CCSprite* s, CCAffineTransform const& parent, CCSpriteBatchNode* batch,
    int z, Paint paint, std::vector<Piece>& out
) {
    if (!s->isVisible()) return true;
    auto t = CCAffineTransformConcat(s->nodeToParentTransform(), parent);

    // Same order as cocos: children behind, the sprite, children in front.
    std::vector<CCSprite*> children;
    for (auto node : CCArrayExt<CCNode*>(s->getChildren())) {
        if (!node) continue;
        auto child = typeinfo_cast<CCSprite*>(node);
        if (!child) return false;
        children.push_back(child);
    }
    std::stable_sort(children.begin(), children.end(), [](CCSprite* a, CCSprite* b) {
        return a->getZOrder() < b->getZOrder();
    });

    auto childPaint = [&](CCSprite* c) {
        if (c == o->m_glowSprite) return Paint::Glow;
        if (c == o->m_colorSprite) return o->m_isColorSpriteBlack ? Paint::DetailBlack : Paint::Detail;
        auto color = c->getColor();
        bool black = color.r == 0 && color.g == 0 && color.b == 0;
        if (!black) return paint;
        return paint == Paint::Detail || paint == Paint::DetailBlack ? Paint::DetailBlack : Paint::MainBlack;
    };

    size_t i = 0;
    for (; i < children.size() && children[i]->getZOrder() < 0; i++) {
        if (!readSprite(o, children[i], t, batch, z, childPaint(children[i]), out)) return false;
    }

    auto size = s->getTextureRect().size;
    if (!s->getDontDraw() && size.width > 0 && size.height > 0) {
        auto from = s->getOffsetPosition();
        auto quad = s->getQuad();
        Piece p { batch, {}, paint };
        p.sprite.z = z;
        float flags = (s->isOpacityModifyRGB() ? 1.f : 0.f) + (o->m_isDontFade || o->m_ignoreFade ? 2.f : 0.f);
        auto corner = [&](int k, float x, float y, ccTex2F uv) {
            auto at = CCPointApplyAffineTransform(CCPoint(x, y), t);
            p.sprite.v[k] = { at.x, at.y, o->getPositionX(), 0.f, flags, uv.u, uv.v };
        };
        corner(0, from.x, from.y, quad.bl.texCoords);
        corner(1, from.x + size.width, from.y, quad.br.texCoords);
        corner(2, from.x, from.y + size.height, quad.tl.texCoords);
        corner(3, from.x + size.width, from.y + size.height, quad.tr.texCoords);
        out.push_back(p);
    }

    for (; i < children.size(); i++) {
        if (!readSprite(o, children[i], t, batch, z, childPaint(children[i]), out)) return false;
    }
    return true;
}

bool isInside(CCNode* node, CCNode* ancestor) {
    for (; node; node = node->getParent()) {
        if (node == ancestor) return true;
    }
    return false;
}

bool readTop(GameObject* o, CCSprite* s, Paint paint, std::vector<Piece>& out) {
    auto batch = typeinfo_cast<CCSpriteBatchNode*>(s->getParent());
    if (!batch) return false;
    return readSprite(o, s, CCAffineTransformMakeIdentity(), batch, s->getZOrder(), paint, out);
}

bool readObject(GameObject* o, std::vector<Piece>& out) {
    if (!o->getParent()) return false;
    if (!readTop(o, o, o->m_isObjectBlack ? Paint::MainBlack : Paint::Main, out)) return false;
    if (auto s = o->m_colorSprite; s && s->getParent() && !isInside(s, o)) {
        if (!readTop(o, s, o->m_isColorSpriteBlack ? Paint::DetailBlack : Paint::Detail, out)) return false;
    }
    if (auto s = o->m_glowSprite; s && s->getParent() && !isInside(s, o) &&
        !(o->m_colorSprite && isInside(s, o->m_colorSprite))) {
        if (!readTop(o, s, Paint::Glow, out)) return false;
    }
    return !out.empty();
}

// ---------------------------------------------------------------- colors

bool usesDetail(Paint p) {
    return p == Paint::Detail || p == Paint::DetailBlack;
}

int channelOf(GameObject* o, bool detail) {
    int id = detail ? o->m_activeDetailColorID : o->m_activeMainColorID;
    if (id > 0) return id;
    return detail ? o->getSecondaryColorMode() : o->getMainColorMode();
}

int paletteIndex(GameObject* o, Paint paint, std::map<ColorKey, int>& known) {
    bool detail = usesDetail(paint);
    int channel = channelOf(o, detail);
    auto c = detail ? o->m_detailColor : o->m_baseColor;
    int kind = static_cast<int>(paint);
    if (paint == Paint::Glow) {
        kind += (o->m_glowColorIsLBG ? 10 : 0) + (o->m_cantColorGlow ? 20 : 0);
    }
    ColorKey key { kind, channel, false, 0, 0, 0, false, false, 1.f };
    if (c) {
        key = {
            kind, channel, c->m_usesHSV, c->m_hsv.h, c->m_hsv.s, c->m_hsv.v,
            c->m_hsv.absoluteSaturation, c->m_hsv.absoluteBrightness, c->m_opacity
        };
    }
    auto [it, added] = known.try_emplace(key, static_cast<int>(g.palette.size()));
    if (added) {
        if (g.palette.size() >= gpu::kPaletteSize) {
            known.erase(it);
            return -1;
        }
        g.palette.push_back({ paint, channel, o });
    }
    return it->second;
}

void updatePalette() {
    for (size_t i = 0; i < g.palette.size(); i++) {
        auto const& e = g.palette[i];
        bool main = !usesDetail(e.paint);
        ccColor3B color { 0, 0, 0 };
        if (e.paint == Paint::Main || e.paint == Paint::Detail) {
            color = e.sample->getActiveColorForMode(e.channel, main);
        }
        else if (e.paint == Paint::Glow) {
            if (e.sample->m_cantColorGlow) color = { 255, 255, 255 };
            else if (e.sample->m_glowColorIsLBG) color = g.owner->m_effectManager->activeColorForIndex(1007);
            else color = e.sample->getActiveColorForMode(e.channel, true);
        }
        float opacity = std::clamp(e.sample->opacityModForMode(e.channel, main), 0.f, 1.f);
        auto p = &g.pixels[i * 4];
        p[0] = color.r;
        p[1] = color.g;
        p[2] = color.b;
        p[3] = static_cast<uint8_t>(opacity * 255.f + 0.5f);
    }
    g.program.uploadPalette(g.pixels.data(), static_cast<int>(g.palette.size()));
}

} // namespace

// ---------------------------------------------------------------- public functions

namespace gpuobjects {

void clear(PlayLayer* owner) {
    if (owner && owner != g.owner) return;
    for (auto& [node, batch] : g.batches) batch->release(true);
    g.program.release(true);
    g.batches.clear();
    g.captured.clear();
    g.palette.clear();
    g.owner = nullptr;
    g.total = g.drawn = g.drawnLast = 0;
    g.report.clear();
}

void contextLost(bool stillAlive) {
    for (auto& [node, batch] : g.batches) batch->release(stillAlive);
    g.program.release(stillAlive);
}

void capture(PlayLayer* layer) {
    clear(nullptr);
    if (!layer->m_objects || !layer->m_effectManager) return;

    std::string why;
    if (!gpu::Program::supported(why) || !g.program.ready()) {
        g.report = "GPU renderer off: " + (why.empty() ? g.program.error : why);
        log::warn("{}", g.report);
        return;
    }

    auto started = std::chrono::steady_clock::now();
    auto objects = CCArrayExt<GameObject*>(layer->m_objects);

    Groups used;
    int enterEffects = 0;
    for (auto o : objects) {
        if (!o || !typeinfo_cast<EffectGameObject*>(o)) continue;
        collectGroups(o->getSaveString(layer), used);
        int id = o->m_objectID;
        if ((id >= 22 && id <= 28) || (id >= 55 && id <= 59) || id == 1915 || (id >= 3017 && id <= 3024)) {
            enterEffects++;
        }
    }

    g.pixels.assign(gpu::kPaletteSize * 4, 0);
    std::map<ColorKey, int> known;
    std::map<std::string, int> skipped;
    std::vector<Piece> pieces;
    std::vector<GameObject*> taken;
    int sprites = 0;

    g.capturing = true;
    for (auto o : objects) {
        if (!o) continue;
        g.total++;
        if (auto reason = reasonToSkip(o, used)) {
            skipped[reason]++;
            continue;
        }

        // Let the game place the sprites, read where they went, then take them out again.
        bool wasActive = o->m_isActivated;
        if (!wasActive) o->activateObject();
        pieces.clear();
        bool ok = readObject(o, pieces);
        if (ok) {
            for (auto& p : pieces) {
                int index = paletteIndex(o, p.paint, known);
                if (index < 0) {
                    ok = false;
                    break;
                }
                for (auto& v : p.sprite.v) v.palette = static_cast<float>(index);
            }
        }
        if (ok || !wasActive) o->deactivateObject(true);
        if (!ok) {
            skipped["unreadable"]++;
            continue;
        }

        for (auto& p : pieces) {
            auto& batch = g.batches[p.batch];
            if (!batch) batch = std::make_unique<gpu::Batch>();
            batch->add(p.sprite);
            sprites++;
        }
        taken.push_back(o);
    }
    g.capturing = false;

    for (auto o : taken) layer->removeObjectFromSection(o);
    g.captured.insert(taken.begin(), taken.end());
    for (auto& [node, batch] : g.batches) batch->finish();
    g.owner = layer;

    auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now() - started
    ).count();
    auto name = reinterpret_cast<char const*>(glGetString(GL_RENDERER));
    g.report = fmt::format(
        "{}\nOn GPU: {} of {} objects ({} sprites, {} colors, {} ms)\nLeft to the game:",
        name ? name : "?", taken.size(), g.total, sprites, g.palette.size(), ms
    );
    for (auto& [reason, count] : skipped) g.report += fmt::format(" {} {}", reason, count);
    if (enterEffects) g.report += fmt::format("\n{} enter effects not supported yet", enterEffects);
    log::info("{}", g.report);
}

void newFrame(GJBaseGameLayer* layer) {
    if (!g.owner || layer != static_cast<GJBaseGameLayer*>(g.owner) || g.palette.empty()) return;
    g.drawnLast = g.drawn;
    g.drawn = 0;
    if (g.program.ready()) updatePalette();
}

std::string const& report() {
    return g.report;
}

std::string shortReport() {
    if (!g.owner) return "";
    return fmt::format("   GPU {}/{}", g.captured.size(), g.total);
}

} // namespace gpuobjects

// ---------------------------------------------------------------- hooks

class $modify(TDBatchNode, CCSpriteBatchNode) {
    void draw() {
        if (g.owner && !g.capturing) {
            auto it = g.batches.find(this);
            if (it != g.batches.end() && this->getTexture() && g.program.ready()) {
                kmMat4 projection, view, both;
                kmGLGetMatrix(KM_GL_PROJECTION, &projection);
                kmGLGetMatrix(KM_GL_MODELVIEW, &view);
                kmMat4Multiply(&both, &projection, &view);

                gpu::Rect area;
                if (gpu::visibleArea(both.mat, area)) {
                    auto blend = this->getBlendFunc();
                    ccGLBindVAO(0);
                    ccGLUseProgram(g.program.id());
                    ccGLBlendFunc(blend.src, blend.dst);
                    ccGLBindTexture2D(this->getTexture()->getName());
                    ccGLEnableVertexAttribs(kCCVertexAttribFlag_PosColorTex);
                    g.program.draw(*it->second, both.mat, area);
                    g.drawn += static_cast<int>(it->second->visible());
                }
            }
        }
        CCSpriteBatchNode::draw();
    }
};

// The game must not pick these objects up again, for example on a restart.
class $modify(TDCapturedObject, GameObject) {
    void activateObject() {
        if (!g.captured.empty() && g.captured.contains(this)) return;
        GameObject::activateObject();
    }
};

class $modify(TDSections, GJBaseGameLayer) {
    void addToSection(GameObject* object) {
        if (!g.captured.empty() && g.captured.contains(object)) return;
        GJBaseGameLayer::addToSection(object);
    }

    void updateObjectSection(GameObject* object) {
        if (!g.captured.empty() && g.captured.contains(object)) return;
        GJBaseGameLayer::updateObjectSection(object);
    }
};
