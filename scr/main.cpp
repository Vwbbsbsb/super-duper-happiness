// AI Decorator — Geode v5 / GD 2.2081
// ИИ генерирует JSON с объектами -> мод превращает его в object string и вставляет в редактор.

#include <Geode/Geode.hpp>
#include <Geode/modify/EditorPauseLayer.hpp>
#include <Geode/ui/Popup.hpp>
#include <Geode/ui/TextInput.hpp>
#include <Geode/utils/web.hpp>
#include <Geode/utils/async.hpp>
#include <algorithm>
#include <cmath>
#include <set>
#include <sstream>

using namespace geode::prelude;

namespace {

struct Provider {
    std::string url;
    std::string model;
};

// Все пресеты — OpenAI-совместимые /chat/completions.
// Имена моделей меняются у провайдеров, поэтому их можно переопределить в настройках.
Provider resolveProvider() {
    auto mod = Mod::get();
    auto name = mod->getSettingValue<std::string>("provider");
    auto model = mod->getSettingValue<std::string>("model");

    Provider p;
    if (name == "pollinations") {
        p = {"https://text.pollinations.ai/openai", "openai"};
    } else if (name == "openrouter") {
        p = {"https://openrouter.ai/api/v1/chat/completions", "meta-llama/llama-3.3-70b-instruct:free"};
    } else if (name == "groq") {
        p = {"https://api.groq.com/openai/v1/chat/completions", "llama-3.3-70b-versatile"};
    } else if (name == "gemini") {
        p = {"https://generativelanguage.googleapis.com/v1beta/openai/chat/completions", "gemini-2.5-flash"};
    } else if (name == "cerebras") {
        p = {"https://api.cerebras.ai/v1/chat/completions", "llama-3.3-70b"};
    } else {
        p.url = mod->getSettingValue<std::string>("custom-url");
    }
    if (!model.empty()) p.model = model;
    return p;
}

std::set<int> parsePalette(std::string const& s) {
    std::set<int> out;
    std::stringstream ss(s);
    std::string tok;
    while (std::getline(ss, tok, ',')) {
        try { out.insert(std::stoi(tok)); } catch (...) {}
    }
    return out;
}

// Опасные/геймплейные объекты: в режиме «декор» они вырезаются.
bool isGameplayId(int id) {
    static const std::set<int> g = {
        8, 39, 103, 392, 88, 89, 98,                    // шипы, пилы
        12, 13, 47, 111, 660, 745, 1331,                // порталы режимов
        10, 11, 99, 101, 286, 287, 45, 46,              // гравитация, размер, dual, зеркало
        200, 201, 202, 203, 1334,                       // скорость
        35, 36, 67, 84, 140, 141                        // орбы и пады
    };
    return g.count(id) > 0;
}

std::string jsonEscape(std::string const& s) {
    std::string o;
    o.reserve(s.size() + 8);
    for (unsigned char c : s) {
        switch (c) {
            case '"': o += "\\\""; break;
            case '\\': o += "\\\\"; break;
            case '\n': o += "\\n"; break;
            case '\r': o += "\\r"; break;
            case '\t': o += "\\t"; break;
            default:
                if (c < 0x20) o += fmt::format("\\u{:04x}", (int)c);
                else o += (char)c;
        }
    }
    return o;
}

// Достаём JSON из ответа, даже если модель обернула его в ```json ... ```
std::string extractJson(std::string const& s) {
    auto a = s.find_first_of("{[");
    auto b = s.find_last_of("}]");
    if (a == std::string::npos || b == std::string::npos || b < a) return "";
    return s.substr(a, b - a + 1);
}

struct Snapshot {
    bool has = false;
    float minX = 0.f, minY = 0.f;
    std::string text; // компактное описание выделенных объектов
};

// Если в редакторе что-то выделено — отправляем это ИИ как контекст «укрась вот это».
Snapshot snapshotSelection(LevelEditorLayer* lel) {
    Snapshot s;
    if (!lel || !lel->m_editorUI) return s;
    auto sel = lel->m_editorUI->getSelectedObjects();
    if (!sel || sel->count() == 0) return s;

    float minX = 1e9f, minY = 1e9f;
    for (auto obj : CCArrayExt<GameObject*>(sel)) {
        minX = std::min(minX, obj->getPositionX());
        minY = std::min(minY, obj->getPositionY());
    }
    s.has = true;
    s.minX = minX;
    s.minY = minY;

    int n = 0;
    std::string out;
    for (auto obj : CCArrayExt<GameObject*>(sel)) {
        if (n++ >= 120) break;
        float ux = std::round((obj->getPositionX() - minX) / 30.f * 2.f) / 2.f;
        float uy = std::round((obj->getPositionY() - minY) / 30.f * 2.f) / 2.f;
        out += fmt::format("[{},{},{}]", obj->m_objectID, ux, uy);
    }
    s.text = out;
    return s;
}

} // namespace

class AIPopup : public Popup {
protected:
    LevelEditorLayer* m_lel = nullptr;
    TextInput* m_input = nullptr;
    CCLabelBMFont* m_status = nullptr;
    CCLabelBMFont* m_modeLabel = nullptr;
    bool m_levelMode = false;
    bool m_busy = false;
    Snapshot m_snap;
    async::TaskHolder<web::WebResponse> m_task;

    // Последняя вставленная пачка — для кнопки «Откатить».
    static inline Ref<CCArray> s_lastBatch = nullptr;
    static inline LevelEditorLayer* s_lastLel = nullptr;

    bool init(LevelEditorLayer* lel) {
        if (!Popup::init(380.f, 250.f)) return false;
        m_lel = lel;
        m_snap = snapshotSelection(lel);
        this->setTitle("AI Decorator");

        m_input = TextInput::create(330.f, "Опиши, что сделать (напр. неоновый киберпанк-город)", "chatFont.fnt");
        m_input->setMaxCharCount(300);
        m_mainLayer->addChildAtPosition(m_input, Anchor::Center, {0.f, 40.f});

        m_modeLabel = CCLabelBMFont::create("", "bigFont.fnt");
        m_modeLabel->setScale(0.45f);
        m_mainLayer->addChildAtPosition(m_modeLabel, Anchor::Center, {0.f, 5.f});

        auto modeBtn = CCMenuItemSpriteExtra::create(
            ButtonSprite::create("Режим", 80, true, "goldFont.fnt", "GJ_button_04.png", 28.f, 0.7f),
            this, menu_selector(AIPopup::onMode));
        auto genBtn = CCMenuItemSpriteExtra::create(
            ButtonSprite::create("Создать", 90, true, "goldFont.fnt", "GJ_button_01.png", 28.f, 0.8f),
            this, menu_selector(AIPopup::onGenerate));
        auto undoBtn = CCMenuItemSpriteExtra::create(
            ButtonSprite::create("Откатить", 90, true, "goldFont.fnt", "GJ_button_06.png", 28.f, 0.7f),
            this, menu_selector(AIPopup::onUndo));

        m_buttonMenu->addChildAtPosition(modeBtn, Anchor::Center, {-120.f, -35.f});
        m_buttonMenu->addChildAtPosition(genBtn, Anchor::Center, {0.f, -35.f});
        m_buttonMenu->addChildAtPosition(undoBtn, Anchor::Center, {120.f, -35.f});

        m_status = CCLabelBMFont::create("", "chatFont.fnt");
        m_status->setScale(0.7f);
        m_mainLayer->addChildAtPosition(m_status, Anchor::Bottom, {0.f, 30.f});

        this->refreshMode();
        return true;
    }

    void refreshMode() {
        std::string ctx = m_snap.has ? " | выделено: есть" : " | выделено: нет";
        m_modeLabel->setString(((m_levelMode ? "Режим: ВЕСЬ УРОВЕНЬ" : "Режим: ДЕКОР") + ctx).c_str());
    }

    void setStatus(std::string const& s, bool err = false) {
        m_status->setString(s.c_str());
        m_status->setColor(err ? ccColor3B{255, 90, 90} : ccColor3B{255, 255, 255});
    }

    void onMode(CCObject*) {
        m_levelMode = !m_levelMode;
        this->refreshMode();
    }

    void onUndo(CCObject*) {
        if (!s_lastBatch || s_lastLel != m_lel) {
            return this->setStatus("Нечего откатывать", true);
        }
        int n = 0;
        for (auto obj : CCArrayExt<GameObject*>(s_lastBatch)) {
            if (obj && obj->getParent()) { // уже удалённые пользователем пропускаем
                m_lel->removeObject(obj, true);
                n++;
            }
        }
        s_lastBatch = nullptr;
        this->setStatus(fmt::format("Откатил {} объектов", n));
    }

    void onGenerate(CCObject*) {
        if (m_busy) return;
        auto userPrompt = m_input->getString();
        if (userPrompt.empty()) return this->setStatus("Введи описание", true);

        auto prov = resolveProvider();
        if (prov.url.empty()) return this->setStatus("Не задан URL провайдера (настройки мода)", true);

        auto mod = Mod::get();
        auto key = mod->getSettingValue<std::string>("api-key");
        int maxObj = (int)mod->getSettingValue<int64_t>("max-objects");
        auto palette = mod->getSettingValue<std::string>("palette");

        std::string sys =
            "You generate Geometry Dash editor objects. Reply with ONE JSON object and nothing else "
            "(no markdown, no comments):\n"
            "{\"objects\":[{\"id\":int,\"x\":number,\"y\":number,\"rot\":number?,\"s\":number?,\"c\":int?}]}\n"
            "Units: 1 unit = 1 block = 30px. x grows right from 0, y grows up from 0 (ground level). "
            "rot = degrees, s = scale (0.3..3), c = color channel 1..999 (optional).\n"
            "Use ONLY these object ids: " + palette + ".\n" +
            fmt::format("Return at most {} objects.\n", maxObj);

        if (m_levelMode) {
            sys += "TASK: design a short playable cube-mode level section. Gaps and spike runs must be jumpable "
                   "(max 3-unit gaps, max 2 spikes in a row, ids 8/39/103 are spikes). Keep ~2 units between obstacles, "
                   "add decoration above and below the path. Place the floor with blocks at y=0.\n";
        } else {
            sys += "TASK: add purely decorative objects (no spikes, portals or orbs). Never block the player's path. ";
            if (m_snap.has) {
                sys += "Decorate AROUND the existing structure given below as [id,x,y] in the same units; "
                       "do not overlap it. Existing: " + m_snap.text + "\n";
            } else {
                sys += "Fill an area roughly 30 units wide and 15 units tall.\n";
            }
        }

        std::string body = fmt::format(
            R"({{"model":"{}","temperature":0.8,"messages":[{{"role":"system","content":"{}"}},{{"role":"user","content":"{}"}}]}})",
            jsonEscape(prov.model), jsonEscape(sys), jsonEscape(userPrompt));

        auto req = web::WebRequest();
        req.header("Content-Type", "application/json");
        if (!key.empty()) req.header("Authorization", "Bearer " + key);
        req.bodyString(body);
        req.timeout(std::chrono::seconds(120));

        m_busy = true;
        this->setStatus("Генерация... (может занять до пары минут)");
        m_task.spawn(req.post(prov.url), [this](web::WebResponse resp) {
            this->onResponse(std::move(resp));
        });
    }

    void onResponse(web::WebResponse resp) {
        m_busy = false;
        if (!resp.ok()) {
            log::error("AI request failed: {} {}", resp.code(), resp.string().unwrapOr(""));
            return this->setStatus(fmt::format("Ошибка HTTP {} (см. лог)", resp.code()), true);
        }
        auto json = resp.json();
        if (!json) return this->setStatus("Ответ сервера — не JSON", true);

        auto content = json.unwrap()["choices"][size_t(0)]["message"]["content"].asString().unwrapOr("");
        if (content.empty()) return this->setStatus("Пустой ответ модели", true);
        this->applyObjects(content);
    }

    void applyObjects(std::string const& content) {
        auto js = extractJson(content);
        if (js.empty()) return this->setStatus("ИИ не вернул JSON", true);
        auto parsed = matjson::parse(js);
        if (!parsed) return this->setStatus("Не удалось разобрать JSON от ИИ", true);

        auto root = parsed.unwrap();
        auto list = root.isArray() ? root.asArray() : root["objects"].asArray();
        if (!list) return this->setStatus("В ответе нет массива objects", true);

        auto mod = Mod::get();
        auto allowed = parsePalette(mod->getSettingValue<std::string>("palette"));
        int maxObj = (int)mod->getSettingValue<int64_t>("max-objects");

        // Начало координат: выделение, иначе левый край видимой области.
        auto win = CCDirector::get()->getWinSize();
        auto center = m_lel->m_objectLayer->convertToNodeSpace(CCPoint(win.width / 2.f, win.height / 2.f));
        float originX = m_snap.has && !m_levelMode ? m_snap.minX : std::max(0.f, std::round((center.x - 150.f) / 30.f) * 30.f);
        float originY = m_snap.has && !m_levelMode ? m_snap.minY : 105.f;

        std::string str;
        int count = 0;
        for (auto const& o : list.unwrap()) {
            if (count >= maxObj) break;
            int id = (int)o["id"].asInt().unwrapOr(0);
            if (id <= 0 || id > 5000) continue;
            if (!allowed.empty() && !allowed.count(id)) continue;
            if (!m_levelMode && isGameplayId(id)) continue;

            float px = originX + (float)o["x"].asDouble().unwrapOr(0.0) * 30.f;
            float py = originY + (float)o["y"].asDouble().unwrapOr(0.0) * 30.f;
            px = std::max(0.f, px);
            py = std::clamp(py, 15.f, 2400.f);

            str += fmt::format("1,{},2,{:.1f},3,{:.1f}", id, px, py);
            float rot = (float)o["rot"].asDouble().unwrapOr(0.0);
            if (rot != 0.f) str += fmt::format(",6,{:.1f}", rot);
            float sc = std::clamp((float)o["s"].asDouble().unwrapOr(1.0), 0.2f, 4.f);
            if (std::abs(sc - 1.f) > 0.001f) str += fmt::format(",32,{:.2f}", sc);
            int64_t col = o["c"].asInt().unwrapOr(0);
            if (col >= 1 && col <= 999) str += fmt::format(",21,{}", col);
            str += ";";
            count++;
        }
        if (count == 0) return this->setStatus("Ни один объект не прошёл фильтр (проверь палитру)", true);

        // Если сборка/поведение не устраивает — сверь сигнатуру createObjectsFromString в bindings Geode.
        auto created = m_lel->createObjectsFromString(str, true, true);
        s_lastBatch = created;
        s_lastLel = m_lel;
        this->setStatus(fmt::format("Добавлено объектов: {}", count));
    }

public:
    static AIPopup* create(LevelEditorLayer* lel) {
        auto ret = new AIPopup();
        if (ret->init(lel)) {
            ret->autorelease();
            return ret;
        }
        delete ret;
        return nullptr;
    }
};

#include <Geode/modify/EditorPauseLayer.hpp>
class $modify(AIPauseLayer, EditorPauseLayer) {
    bool init(LevelEditorLayer* lel) {
        if (!EditorPauseLayer::init(lel)) return false;

        auto menu = CCMenu::create();
        auto btn = CCMenuItemSpriteExtra::create(
            ButtonSprite::create("AI", 40, true, "goldFont.fnt", "GJ_button_01.png", 30.f, 0.8f),
            this, menu_selector(AIPauseLayer::onAI));
        menu->addChild(btn);
        auto win = CCDirector::get()->getWinSize();
        menu->setPosition({win.width - 40.f, win.height - 30.f});
        this->addChild(menu);
        return true;
    }

    void onAI(CCObject*) {
        if (auto p = AIPopup::create(m_editorLayer)) p->show();
    }
};
