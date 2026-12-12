#include <Geode/Geode.hpp>
#include <Geode/modify/MenuLayer.hpp>
#include <Geode/modify/LevelCell.hpp>
#include <Geode/modify/LevelInfoLayer.hpp>
#include <Geode/utils/web.hpp>
#include <Geode/utils/async.hpp>
#include <charconv>
#include <map>
#include <unordered_map>

using namespace geode::prelude;

// Idea de compatibilidad: NO tocamos el sprite de dificultad que usan More Difficulties y
// Demons in Between. Dejamos que ellos hagan lo suyo y encima ponemos un sprite propio
// (hijo del GJDifficultySprite) y ocultamos la cara de abajo con opacidad 0.
// Un "vigilante" revisa un rato que nuestro sprite siga puesto, por si otro mod cambia
// la cara mas tarde (por ejemplo cuando termina de descargar sus datos).

namespace cd {

struct Diff {
    std::string name;
    std::string iconUrl;
    float scale = 1.f;
    float offsetX = 0.f;
    float offsetY = 0.f;
    Ref<CCTexture2D> tex;   // se llena cuando termina de descargarse el icono
};

inline std::map<std::string, Diff>& diffs() { static std::map<std::string, Diff> m; return m; }
inline std::unordered_map<int, std::string>& levels() { static std::unordered_map<int, std::string> m; return m; }
inline bool& dataReady() { static bool r = false; return r; }

inline async::TaskHolder<web::WebResponse>& dataTask() {
    static async::TaskHolder<web::WebResponse> t;
    return t;
}
inline std::vector<std::unique_ptr<async::TaskHolder<web::WebResponse>>>& iconTasks() {
    static std::vector<std::unique_ptr<async::TaskHolder<web::WebResponse>>> v;
    return v;
}

inline std::string baseOf(std::string const& url) {
    auto p = url.rfind('/');
    return p == std::string::npos ? url : url.substr(0, p + 1);
}

// URLs absolutas https o rutas relativas al json (ej. "difficulties/x.png")
inline std::string resolve(std::string const& base, std::string const& u) {
    if (u.rfind("https://", 0) == 0) return u;
    if (u.find("://") != std::string::npos) return "";
    std::string r = u;
    while (!r.empty() && r.front() == '/') r.erase(r.begin());
    return base + r;
}

inline int parseInt(std::string const& s) {
    int out = 0;
    auto [p, ec] = std::from_chars(s.data(), s.data() + s.size(), out);
    return ec == std::errc() ? out : 0;
}

// El id del nivel puede ser int o SeedValueRSV segun la version de los bindings
template <class L>
inline int idOf(L* level) {
    if constexpr (requires { level->m_levelID.value(); }) {
        return static_cast<int>(level->m_levelID.value());
    } else {
        return static_cast<int>(level->m_levelID);
    }
}

template <class T>
inline CCTexture2D* textureFromData(T const& data) {
    CCTexture2D* tex = nullptr;
    auto img = new CCImage();
    bool ok = img->initWithImageData(
        const_cast<void*>(static_cast<void const*>(data.data())),
        static_cast<int>(data.size()), CCImage::kFmtUnKnown, 0, 0, 8
    );
    if (ok) {
        auto t = new CCTexture2D();
        if (t->initWithImage(img)) tex = t; else t->release();
    }
    img->release();
    return tex;   // devuelve con 1 referencia
}

template <class F>
inline void forEachObject(matjson::Value const& v, F&& fn) {
    if (!v.isObject()) return;
    for (auto const& [key, val] : v) {
        fn(std::string(key), val);
    }
}

inline void parseData(std::string const& url, matjson::Value const& v) {
    auto base = baseOf(url);
    diffs().clear();
    levels().clear();

    // 1) definiciones de dificultades
    forEachObject(v["difficulties"], [&](std::string const& key, matjson::Value const& val) {
        Diff d;
        d.name = val["name"].asString().unwrapOr(key);
        auto icon = val["icon"].asString().unwrapOr("");
        if (!icon.empty()) d.iconUrl = resolve(base, icon);
        d.scale = static_cast<float>(val["scale"].asDouble().unwrapOr(1.0));
        d.offsetX = static_cast<float>(val["offsetX"].asDouble().unwrapOr(0.0));
        d.offsetY = static_cast<float>(val["offsetY"].asDouble().unwrapOr(0.0));
        diffs()[key] = std::move(d);
    });

    // 2) "levels": { "id": "dificultad" }
    forEachObject(v["levels"], [&](std::string const& key, matjson::Value const& val) {
        int id = parseInt(key);
        if (id <= 0) return;
        if (auto s = val.asString()) levels()[id] = s.unwrap();
        else if (auto s2 = val["difficulty"].asString()) levels()[id] = s2.unwrap();
    });

    // 3) "groups": { "dificultad": [id, id, ...] }  (mas comodo para muchos niveles)
    forEachObject(v["groups"], [&](std::string const& key, matjson::Value const& val) {
        auto arr = val.asArray();
        if (!arr) return;
        for (auto const& idv : arr.unwrap()) {
            auto n = idv.asInt();
            if (n && n.unwrap() > 0) levels()[static_cast<int>(n.unwrap())] = key;
        }
    });

    dataReady() = true;
    log::info("Dificultades: {} definidas, {} niveles", diffs().size(), levels().size());

    // 4) descargar los iconos
    for (auto const& [key, d] : diffs()) {
        if (d.iconUrl.empty()) continue;
        std::string k = key;
        auto holder = std::make_unique<async::TaskHolder<web::WebResponse>>();
        holder->spawn(web::WebRequest().get(d.iconUrl), [k](web::WebResponse res) {
            if (!res.ok()) {
                log::warn("No se pudo descargar el icono de '{}' (HTTP {})", k, res.code());
                return;
            }
            auto tex = textureFromData(res.data());
            if (!tex) {
                log::warn("Icono de '{}' no es una imagen valida", k);
                return;
            }
            diffs()[k].tex = Ref<CCTexture2D>(tex);
            tex->release();
        });
        iconTasks().push_back(std::move(holder));
    }
}

inline void loadData() {
    static bool started = false;
    if (started) return;
    started = true;

    auto url = Mod::get()->getSettingValue<std::string>("data-url");
    dataTask().spawn(web::WebRequest().get(url), [url](web::WebResponse res) {
        if (!res.ok()) {
            log::warn("No se pudo leer {} (HTTP {})", url, res.code());
            return;
        }
        auto json = res.json();
        if (!json) {
            log::warn("difficulties.json invalido");
            return;
        }
        parseData(url, json.unwrap());
    });
}

inline void collectFaces(CCNode* n, std::vector<GJDifficultySprite*>& out) {
    if (!n) return;
    if (auto f = typeinfo_cast<GJDifficultySprite*>(n)) out.push_back(f);
    auto kids = n->getChildren();
    if (!kids) return;
    for (unsigned i = 0; i < kids->count(); i++) {
        collectFaces(static_cast<CCNode*>(kids->objectAtIndex(i)), out);
    }
}

// Pone (o quita) el sprite de dificultad personalizada dentro de "root".
// El sprite se agrega al nodo raiz con un zOrder muy alto, asi queda POR ENCIMA de cualquier
// cara (la original o la que ponga otro mod), y se ocultan las caras de abajo.
// Devuelve true si ya no hace falta reintentar.
inline bool applyTo(CCNode* root, int levelID) {
    if (!root) return true;

    std::vector<GJDifficultySprite*> faces;
    collectFaces(root, faces);
    if (faces.empty()) return true;

    // cara principal: la de id "difficulty-sprite", o la primera que haya
    GJDifficultySprite* face = faces.front();
    if (auto byId = typeinfo_cast<GJDifficultySprite*>(root->getChildByIDRecursive("difficulty-sprite"))) {
        face = byId;
    }

    auto overlayID = "custom-difficulty"_spr;
    auto old = root->getChildByID(overlayID);

    if (!dataReady()) return false;   // todavia no llegaron los datos

    CCTexture2D* tex = nullptr;
    Diff* diff = nullptr;
    auto it = levels().find(levelID);
    if (it != levels().end()) {
        auto d = diffs().find(it->second);
        if (d != diffs().end()) {
            diff = &d->second;
            tex = diff->tex;
        }
    }

    // Este nivel no tiene dificultad personalizada: dejar la cara original
    if (!diff) {
        if (old) {
            old->removeFromParent();
            for (auto f : faces) f->setOpacity(255);
        }
        return true;
    }

    if (!tex) return false;   // icono aun descargandose

    auto fs = face->getContentSize();
    auto ts = tex->getContentSize();
    if (ts.width <= 0.f || ts.height <= 0.f) return true;

    // Medidas y posicion de la cara en el espacio del nodo raiz
    // (funciona aunque la cara este anidada dentro de otros nodos escalados)
    auto toRoot = [&](CCPoint p) {
        return root->convertToNodeSpace(face->convertToWorldSpace(p));
    };
    auto origin = toRoot({0.f, 0.f});
    float w = ccpDistance(origin, toRoot({fs.width, 0.f}));
    float h = ccpDistance(origin, toRoot({0.f, fs.height}));
    if (w <= 0.f || h <= 0.f) return false;   // la cara aun no tiene tamano: reintentar
    auto center = toRoot({fs.width / 2 + diff->offsetX, fs.height / 2 + diff->offsetY});
    float k = std::min(w / ts.width, h / ts.height) * diff->scale;

    CCSprite* ov = old ? typeinfo_cast<CCSprite*>(old) : nullptr;
    if (!ov) {
        ov = CCSprite::createWithTexture(tex);
        ov->setID(overlayID);
        root->addChild(ov, 9999);
    } else if (ov->getTexture() != tex) {
        ov->setTexture(tex);
        ov->setTextureRect(CCRect{0.f, 0.f, ts.width, ts.height});
    }
    ov->setScale(k);
    ov->setPosition(center);

    // ocultar solo la imagen de las caras de abajo (el brillo de featured/epic se queda)
    for (auto f : faces) f->setOpacity(0);
    return true;
}

} // namespace cd

// Revisa cada medio segundo durante unos segundos que la dificultad siga puesta
class DiffWatcher : public CCNode {
protected:
    int m_levelID = 0;
    int m_ticks = 0;

    bool init(int levelID) {
        if (!CCNode::init()) return false;
        m_levelID = levelID;
        this->schedule(schedule_selector(DiffWatcher::tick), .5f);
        return true;
    }

    void tick(float) {
        m_ticks++;
        bool settled = cd::applyTo(this->getParent(), m_levelID);
        // minimo 12 revisiones (6 s) para ganarle a otros mods que cambian la cara tarde;
        // si los datos aun no llegan, seguir hasta 40 (20 s)
        if ((settled && m_ticks >= 12) || m_ticks >= 40) {
            this->unschedule(schedule_selector(DiffWatcher::tick));
            this->removeFromParent();
        }
    }

public:
    static DiffWatcher* create(int levelID) {
        auto ret = new DiffWatcher();
        if (ret->init(levelID)) {
            ret->autorelease();
            return ret;
        }
        delete ret;
        return nullptr;
    }
};

namespace cd {
inline void attach(CCNode* node, GJGameLevel* level) {
    if (!node || !level) return;
    int id = idOf(level);

    auto watcherID = "custom-difficulty-watcher"_spr;
    if (auto w = node->getChildByID(watcherID)) w->removeFromParent();   // celdas reutilizadas

    cd::applyTo(node, id);
    if (auto w = DiffWatcher::create(id)) {
        w->setID(watcherID);
        node->addChild(w);
    }
}
}

class $modify(CDLevelCell, LevelCell) {
    void loadFromLevel(GJGameLevel* level) {
        LevelCell::loadFromLevel(level);
        cd::attach(this, level);
    }
};

class $modify(CDLevelInfoLayer, LevelInfoLayer) {
    bool init(GJGameLevel* level, bool challenge) {
        if (!LevelInfoLayer::init(level, challenge)) return false;
        cd::attach(this, level);
        return true;
    }
};

class $modify(CDMenuLayer, MenuLayer) {
    bool init() {
        if (!MenuLayer::init()) return false;
        cd::loadData();   // una vez por sesion
        return true;
    }
};
