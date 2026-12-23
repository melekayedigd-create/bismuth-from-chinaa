// Moves decoration out of Geometry Dash's own drawing and into GPU memory.
//
// Still decoration is simply drawn from there. For decoration that is moved, faded or
// toggled by triggers, the game keeps doing the logic: one object per group combination
// is watched and the GPU applies its offset, opacity and state to all the others.
//
// Blocks and spikes are only drawn from the GPU. They stay in all of the game's lists and keep
// their active state, so collisions work as before.

#include "GpuObjects.hpp"

#include <Geode/modify/CCSpriteBatchNode.hpp>
#include <Geode/modify/GJBaseGameLayer.hpp>
#include <Geode/modify/GameObject.hpp>

#include <array>
#include <bitset>
#include <chrono>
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
    int group;
};

// All objects that share the same set of trigger-controlled groups.
struct Group {
    GameObject* first = nullptr;
    GameObject* last = nullptr;
    double firstX = 0, firstY = 0, lastX = 0, lastY = 0;
    float rotation = 0, scaleX = 0, scaleY = 0;
    std::vector<GameObject*> members;
    bool dropped = false; // given back to the game
};

constexpr int kMaxSprites = 400000; // keeps memory use reasonable on a tablet

struct State {
    PlayLayer* owner = nullptr;
    std::unordered_map<CCSpriteBatchNode*, std::unique_ptr<gpu::Batch>> batches;
    std::unordered_set<GameObject*> captured;
    std::unordered_set<GameObject*> shells; // blocks: logic in the game, picture on the GPU
    std::vector<PaletteEntry> palette;
    std::vector<uint8_t> pixels;
    gpu::Program program;
    int total = 0;
    std::vector<Group> groups; // 0 = never moves
    gpu::Motion motion;
    int drawn = 0;       // sprites sent in this frame
    int dropped = 0;     // groups given back
    float cpuMs = 0.f;   // time this mod used on the CPU in this frame
    float colorMs = 0.f; // part of it spent on colors and groups
    std::chrono::steady_clock::time_point lastFrame{};
    int slowFrames = 0;
    int framesSeen = 0;
    int moveChecks = 0;
    bool movesWork = true;
    bool capturing = false;
    std::string report;
};

State g;

float msSince(std::chrono::steady_clock::time_point t) {
    return std::chrono::duration<float, std::milli>(std::chrono::steady_clock::now() - t).count();
}

using ColorKey = std::tuple<int, int, int, bool, float, float, float, bool, bool, float>;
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

// Triggers that only move, fade, color or switch whole groups, or run other triggers.
// The groups of every other trigger (rotate, scale, follow, area...) stay with the game.
bool isSimpleTrigger(int id) {
    static std::unordered_set<int> const simple = {
        901, 899, 1006, 1007, 1049, 1268, 1595, 1611, 1616, 1811, 1815, 1817, 1912, 2068
    };
    return simple.contains(id);
}

// ---------------------------------------------------------------- which objects are safe

bool isDecoration(GameObject* o) {
    return o->m_objectType == GameObjectType::Decoration || o->m_isNoTouch;
}

bool isBlock(GameObject* o) {
    return o->m_objectType == GameObjectType::Solid || o->m_objectType == GameObjectType::Hazard ||
        o->m_objectType == GameObjectType::Slope;
}

bool isPlainDecoration(GameObject* o) {
    auto name = typeid(*o).name();
    if (std::strcmp(name, typeid(GameObject).name()) == 0) return true;
    if (std::strcmp(name, typeid(EnhancedGameObject).name()) != 0) return false;
    auto e = static_cast<EnhancedGameObject*>(o);
    return !e->m_usesSpecialAnimation && !e->m_hasCustomAnimation && !e->m_hasCustomRotation &&
        e->m_frames <= 1 && e->m_rotationSpeed == 0.f;
}

char const* reasonToSkip(GameObject* o, Groups const& complex, Groups const& simple, bool moving, bool blocks) {
    if (!isPlainDecoration(o)) return "special";
    if (o->m_isTrigger || o->m_isUIObject || o->m_isHide || o->m_isInvisible) return "special";
    if (!isDecoration(o) && !(blocks && isBlock(o))) return "solid";
    if (o->m_hasAnimatedChild || o->m_usesAudioScale) return "animated";
    if (o->m_hasParticles || o->m_particle) return "particles";
    if (o->m_hasGroupParent || o->m_hasAreaParent) return "parented";
    if (o->m_isDisabled || o->m_isGroupDisabled) return "parented";
    if (o->m_groups) {
        for (int i = 0; i < o->m_groupCount && i < 10; i++) {
            int id = (*o->m_groups)[i];
            if (id <= 0 || id >= 10000) continue;
            if (complex.test(id)) return "rotated/scaled";
            if (!moving && simple.test(id)) return "moving";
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
    int z, int group, Paint paint, std::vector<Piece>& out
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
        if (!readSprite(o, children[i], t, batch, z, group, childPaint(children[i]), out)) return false;
    }

    auto size = s->getTextureRect().size;
    if (!s->getDontDraw() && size.width > 0 && size.height > 0) {
        auto from = s->getOffsetPosition();
        auto quad = s->getQuad();
        Piece p { batch, {}, paint };
        p.sprite.z = z;
        int flags = (s->isOpacityModifyRGB() ? 1 : 0) + (o->m_isDontFade || o->m_ignoreFade ? 2 : 0);
        auto corner = [&](int k, float x, float y, ccTex2F uv) {
            auto at = CCPointApplyAffineTransform(CCPoint(x, y), t);
            p.sprite.v[k] = gpu::makeVertex(at.x, at.y, o->getPositionX(), 0, flags, group, uv.u, uv.v);
        };
        corner(0, from.x, from.y, quad.bl.texCoords);
        corner(1, from.x + size.width, from.y, quad.br.texCoords);
        corner(2, from.x, from.y + size.height, quad.tl.texCoords);
        corner(3, from.x + size.width, from.y + size.height, quad.tr.texCoords);
        out.push_back(p);
    }

    for (; i < children.size(); i++) {
        if (!readSprite(o, children[i], t, batch, z, group, childPaint(children[i]), out)) return false;
    }
    return true;
}

bool isInside(CCNode* node, CCNode* ancestor) {
    for (; node; node = node->getParent()) {
        if (node == ancestor) return true;
    }
    return false;
}

bool readTop(GameObject* o, CCSprite* s, int group, Paint paint, std::vector<Piece>& out) {
    auto batch = typeinfo_cast<CCSpriteBatchNode*>(s->getParent());
    if (!batch) return false;
    return readSprite(o, s, CCAffineTransformMakeIdentity(), batch, s->getZOrder(), group, paint, out);
}

bool readObject(GameObject* o, int group, std::vector<Piece>& out) {
    if (!o->getParent()) return false;
    if (!readTop(o, o, group, o->m_isObjectBlack ? Paint::MainBlack : Paint::Main, out)) return false;
    if (auto s = o->m_colorSprite; s && s->getParent() && !isInside(s, o)) {
        if (!readTop(o, s, group, o->m_isColorSpriteBlack ? Paint::DetailBlack : Paint::Detail, out)) return false;
    }
    if (auto s = o->m_glowSprite; s && s->getParent() && !isInside(s, o) &&
        !(o->m_colorSprite && isInside(s, o->m_colorSprite))) {
        if (!readTop(o, s, group, Paint::Glow, out)) return false;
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

int paletteIndex(GameObject* o, int group, Paint paint, std::map<ColorKey, int>& known) {
    bool detail = usesDetail(paint);
    int channel = channelOf(o, detail);
    auto c = detail ? o->m_detailColor : o->m_baseColor;
    int kind = static_cast<int>(paint);
    if (paint == Paint::Glow) {
        kind += (o->m_glowColorIsLBG ? 10 : 0) + (o->m_cantColorGlow ? 20 : 0);
    }
    ColorKey key { group, kind, channel, false, 0, 0, 0, false, false, 1.f };
    if (c) {
        key = {
            group, kind, channel, c->m_usesHSV, c->m_hsv.h, c->m_hsv.s, c->m_hsv.v,
            c->m_hsv.absoluteSaturation, c->m_hsv.absoluteBrightness, c->m_opacity
        };
    }
    auto [it, added] = known.try_emplace(key, static_cast<int>(g.palette.size()));
    if (added) {
        if (g.palette.size() >= gpu::kPaletteSize) {
            known.erase(it);
            return -1;
        }
        g.palette.push_back({ paint, channel, o, group });
    }
    return it->second;
}

void updatePalette() {
    for (size_t i = 0; i < g.palette.size(); i++) {
        auto const& e = g.palette[i];
        if (e.group && (g.groups[e.group].dropped || e.sample->m_isGroupDisabled)) {
            g.pixels[i * 4 + 3] = 0;
            continue;
        }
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
        float opacity = e.sample->opacityModForMode(e.channel, main);
        if (e.group) opacity *= e.sample->groupOpacityMod();
        opacity = std::clamp(opacity, 0.f, 1.f);
        auto p = &g.pixels[i * 4];
        p[0] = color.r;
        p[1] = color.g;
        p[2] = color.b;
        p[3] = static_cast<uint8_t>(opacity * 255.f + 0.5f);
    }
}

void dropGroup(Group& group) {
    if (group.dropped) return;
    group.dropped = true;
    g.dropped++;
    for (auto o : group.members) {
        if (g.shells.erase(o)) {
            o->m_isActivated = false; // the game shows it again on the next frame
        }
        else if (g.captured.erase(o)) { // first, or our hooks refuse the object
            g.owner->addToSection(o);
        }
    }
    group.members.clear();
}

void updateGroups() {
    for (size_t i = 1; i < g.groups.size(); i++) {
        auto& group = g.groups[i];
        if (group.dropped) continue;
        double x = group.first->m_positionX - group.firstX;
        double y = group.first->m_positionY - group.firstY;
        double x2 = group.last->m_positionX - group.lastX;
        double y2 = group.last->m_positionY - group.lastY;
        // The two furthest members must move together, and nothing may turn or grow.
        if (std::abs(x - x2) > 0.5 || std::abs(y - y2) > 0.5 ||
            std::abs(group.first->getRotation() - group.rotation) > 0.05f ||
            std::abs(group.first->getScaleX() - group.scaleX) > 0.01f ||
            std::abs(group.first->getScaleY() - group.scaleY) > 0.01f) {
            dropGroup(group);
            continue;
        }
        g.motion.xy[i * 2] = static_cast<float>(x);
        g.motion.xy[i * 2 + 1] = static_cast<float>(y);
        auto at = &g.pixels[(gpu::kPaletteSize + i * 2) * 4];
        gpu::encode(at, static_cast<float>(x));
        gpu::encode(at + 4, static_cast<float>(y));
    }
    g.motion.check(static_cast<int>(g.groups.size()));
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
    g.shells.clear();
    g.palette.clear();
    g.owner = nullptr;
    g.groups.clear();
    g.motion = {};
    g.total = g.drawn = g.dropped = 0;
    g.cpuMs = g.colorMs = 0.f;
    g.lastFrame = {};
    g.slowFrames = g.framesSeen = g.moveChecks = 0;
    g.movesWork = true;
    g.report.clear();
}

void contextLost(bool stillAlive) {
    for (auto& [node, batch] : g.batches) batch->release(stillAlive);
    g.program.release(stillAlive);
}

void capture(PlayLayer* layer, bool moving, bool blocks) {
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

    Groups complex, simple;
    int enterEffects = 0;
    for (auto o : objects) {
        if (!o || !typeinfo_cast<EffectGameObject*>(o)) continue;
        int id = o->m_objectID;
        collectGroups(o->getSaveString(layer), isSimpleTrigger(id) ? simple : complex);
        if ((id >= 22 && id <= 28) || (id >= 55 && id <= 59) || id == 1915 || (id >= 3017 && id <= 3024)) {
            enterEffects++;
        }
    }

    g.pixels.assign(gpu::kPaletteWidth * gpu::kTextureHeight * 4, 0);
    g.groups.resize(1);
    std::map<std::vector<short>, int> knownGroups;
    std::map<ColorKey, int> known;
    std::map<std::string, int> skipped;
    std::vector<Piece> pieces;
    std::vector<GameObject*> taken;
    int sprites = 0;

    g.capturing = true;
    for (auto o : objects) {
        if (!o) continue;
        g.total++;
        if (auto reason = reasonToSkip(o, complex, simple, moving, blocks)) {
            skipped[reason]++;
            continue;
        }

        if (sprites >= kMaxSprites) {
            skipped["over the limit"]++;
            continue;
        }

        std::vector<short> ids;
        if (o->m_groups) {
            for (int i = 0; i < o->m_groupCount && i < 10; i++) {
                int id = (*o->m_groups)[i];
                if (id > 0 && id < 10000 && simple.test(id)) ids.push_back(static_cast<short>(id));
            }
        }
        int group = 0;
        if (!ids.empty()) {
            std::sort(ids.begin(), ids.end());
            auto found = knownGroups.find(ids);
            if (found != knownGroups.end()) {
                group = found->second;
            }
            else if (g.groups.size() < gpu::kMaxGroups) {
                group = static_cast<int>(g.groups.size());
            }
            else {
                skipped["too many groups"]++;
                continue;
            }
        }

        // Let the game place the sprites, read where they went, then take them out again.
        bool wasActive = o->m_isActivated;
        if (!wasActive) o->activateObject();
        pieces.clear();
        bool ok = readObject(o, group, pieces);
        size_t colorsBefore = g.palette.size();
        if (ok) {
            for (auto& p : pieces) {
                int index = paletteIndex(o, group, p.paint, known);
                if (index < 0) {
                    ok = false;
                    break;
                }
                for (auto& v : p.sprite.v) v.palette = static_cast<uint16_t>(index);
            }
        }
        if (ok || !wasActive) o->deactivateObject(true);
        if (!ok) {
            // Forget colors added for this object, so nothing points at it or its group.
            std::erase_if(known, [&](auto const& e) {
                return e.second >= static_cast<int>(colorsBefore);
            });
            while (g.palette.size() > colorsBefore) g.palette.pop_back();
            skipped["hidden at start"]++;
            continue;
        }

        if (group) {
            if (group == static_cast<int>(g.groups.size())) {
                knownGroups[ids] = group;
                auto& made = g.groups.emplace_back();
                made.first = o;
                made.firstX = o->m_positionX;
                made.firstY = o->m_positionY;
                made.rotation = o->getRotation();
                made.scaleX = o->getScaleX();
                made.scaleY = o->getScaleY();
            }
            auto& info = g.groups[group];
            info.members.push_back(o);
            // Remember the member furthest from the first: a rotation shows there first.
            auto distance = [&](double x, double y) {
                return std::abs(x - info.firstX) + std::abs(y - info.firstY);
            };
            if (!info.last || distance(o->m_positionX, o->m_positionY) > distance(info.lastX, info.lastY)) {
                info.last = o;
                info.lastX = o->m_positionX;
                info.lastY = o->m_positionY;
            }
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

    for (auto o : taken) {
        if (isDecoration(o)) {
            layer->removeObjectFromSection(o);
            g.captured.insert(o);
        }
        else {
            g.shells.insert(o);
        }
    }
    for (auto& [node, batch] : g.batches) batch->finish();
    g.owner = layer;

    auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now() - started
    ).count();
    auto name = reinterpret_cast<char const*>(glGetString(GL_RENDERER));
    g.report = fmt::format(
        "{}\nOn GPU: {} of {} objects ({} sprites, {} colors, {} moving groups, {} ms)\nLeft to the game:",
        name ? name : "?", taken.size(), g.total, sprites, g.palette.size(), g.groups.size() - 1, ms
    );
    for (auto& [reason, count] : skipped) g.report += fmt::format(" {} {}", reason, count);
    if (enterEffects) g.report += fmt::format("\n{} enter effects not supported yet", enterEffects);
    log::info("{}", g.report);
}

// Gives every object back to the game, in the middle of a level.
static void giveBack(float frameMs) {
    auto layer = g.owner;
    int rebuilds = 0;
    for (auto& [node, batch] : g.batches) rebuilds += batch->rebuilds;
    auto text = fmt::format(
        "GPU objects turned OFF, too slow here\n{:.0f} ms per frame, mod CPU {:.1f} ms (colors {:.1f})\n"
        "{} sprites sent, {} colors, {} lists, {} rebuilds",
        frameMs, g.cpuMs, g.colorMs, g.drawn, g.palette.size(), g.batches.size(), rebuilds
    );
    log::warn("{}", text);

    auto objects = std::vector<GameObject*>(g.captured.begin(), g.captured.end());
    for (auto o : g.shells) o->m_isActivated = false;
    clear(nullptr); // first, or our hooks refuse the objects
    for (auto o : objects) layer->addToSection(o);
    g.report = text;
}

void newFrame(GJBaseGameLayer* layer) {
    if (!g.owner || layer != static_cast<GJBaseGameLayer*>(g.owner) || g.palette.empty()) return;

    // Safety net: several terrible frames in a row mean this level does not suit us.
    float frameMs = g.lastFrame.time_since_epoch().count() ? msSince(g.lastFrame) : 0.f;
    g.lastFrame = std::chrono::steady_clock::now();
    g.framesSeen++;
    g.slowFrames = frameMs > 150.f ? g.slowFrames + 1 : 0;
    if (g.framesSeen > 30 && g.slowFrames >= 3) {
        giveBack(frameMs);
        return;
    }

    g.drawn = 0;
    if (!g.movesWork) {
        for (size_t i = 1; i < g.groups.size(); i++) dropGroup(g.groups[i]);
    }
    updateGroups();
    if (g.program.ready()) {
        updatePalette();
        g.program.upload(g.pixels.data(), static_cast<int>(g.palette.size()), static_cast<int>(g.groups.size()));
    }
    g.colorMs = g.cpuMs = msSince(g.lastFrame);
}

std::string const& report() {
    return g.report;
}

std::string shortReport() {
    if (!g.owner) return g.report.empty() ? "" : "\n" + g.report;
    return fmt::format(
        "\nGPU {}/{}   sent {}   mod {:.1f} ms{}", g.captured.size() + g.shells.size(), g.total, g.drawn, g.cpuMs,
        g.dropped ? fmt::format("   groups given back {}", g.dropped) : ""
    );
}

} // namespace gpuobjects

// ---------------------------------------------------------------- hooks

class $modify(TDBatchNode, CCSpriteBatchNode) {
    void draw() {
        if (g.owner && !g.capturing) {
            auto it = g.batches.find(this);
            if (it != g.batches.end() && this->getTexture() && g.program.ready()) {
                auto started = std::chrono::steady_clock::now();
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
                    g.program.draw(*it->second, both.mat, area, g.motion, blend.src == GL_SRC_ALPHA);
                    g.drawn += static_cast<int>(it->second->visible());
                }
                g.cpuMs += msSince(started);
            }
        }
        CCSpriteBatchNode::draw();
    }
};

// The game must not pick these objects up again, for example on a restart.
class $modify(TDCapturedObject, GameObject) {
    void activateObject() {
        if (!g.captured.empty() && g.captured.contains(this)) return;
        if (!g.shells.empty() && g.shells.contains(this)) {
            m_isActivated = true; // active for the game, but without its own sprites
            return;
        }
        GameObject::activateObject();
    }

    void deactivateObject(bool now) {
        if (!g.shells.empty() && g.shells.contains(this)) {
            m_isActivated = false;
            return;
        }
        GameObject::deactivateObject(now);
    }
};

class $modify(TDSections, GJBaseGameLayer) {
    void addToSection(GameObject* object) {
        if (!g.captured.empty() && g.captured.contains(object)) return;
        GJBaseGameLayer::addToSection(object);
    }

    // Checks once that the game really updates objects that are not on screen lists.
    // If it does not, moving objects go back to the game instead of standing still.
    void moveObjects(CCArray* objects, double dx, double dy, bool lockPlayerY) {
        GameObject* watched = nullptr;
        if (g.owner && g.movesWork && g.moveChecks < 200 && objects && objects->count() > 0 &&
            std::abs(dx) + std::abs(dy) > 0.001) {
            auto o = static_cast<GameObject*>(objects->objectAtIndex(0));
            if (g.captured.contains(o) || g.shells.contains(o)) watched = o;
        }
        double x = watched ? watched->m_positionX : 0;
        double y = watched ? watched->m_positionY : 0;
        GJBaseGameLayer::moveObjects(objects, dx, dy, lockPlayerY);
        if (watched) {
            g.moveChecks++;
            if (watched->m_positionX == x && watched->m_positionY == y) g.movesWork = false;
        }
    }

    void updateObjectSection(GameObject* object) {
        if (!g.captured.empty() && g.captured.contains(object)) return;
        GJBaseGameLayer::updateObjectSection(object);
    }
};
