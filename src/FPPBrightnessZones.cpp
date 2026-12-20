// fpp-brightness-zones
//
// Multi-zone brightness for FPP, based on fpp-brightness by Daniel Kulp
// (https://github.com/FalconChristmas/fpp-brightness, GPL-3.0).
//
// The original applies one brightness to every output channel through a
// 256-entry lookup table, just before the data goes to the outputs. This one
// keeps that approach but has a list of zones, each with its own level and
// its own fade, plus a Master level that scales everything:
//
//   channel in zone Z      -> value * Master% * Z%
//                             (or value * Z% if the zone doesn't follow Master)
//   channel in no zone     -> value * Master%
//   excluded channel       -> left alone
//
// Zones are defined by channel ranges and/or Pixel Overlay Model names (with
// * and ? wildcards). If a channel is in more than one zone, the zone lower in
// the list wins, so a broad zone can sit at the top and more specific zones
// below it can override parts of it.

#include <fpp-pch.h>

#include <fstream>
#include <sstream>
#include <string>
#include <algorithm>
#include <cstring>
#include <cerrno>
#include <climits>
#include <cstdlib>
#include <cmath>
#include <cctype>
#include <map>
#include <mutex>

#include <unistd.h>

#include "fpphttp.h"
#include "common.h"
#include "settings.h"
#include "Plugin.h"
#include "Plugins.h"
#include "log.h"
#include "Events.h"
#include "MultiSync.h"
#include "channeloutput/ChannelOutputSetup.h"
#include "commands/Commands.h"
#include "Sequence.h"
#include "Warnings.h"

// 0-based, inclusive channel pair.
typedef std::pair<uint32_t, uint32_t> Range;

static bool parseInt(const std::string &s, int &out)
{
    const char *str = s.c_str();
    char *end = nullptr;
    errno = 0;
    long v = std::strtol(str, &end, 10);
    if (end == str || errno == ERANGE || v < INT_MIN || v > INT_MAX)
    {
        return false;
    }
    out = (int)v;
    return true;
}

// Seconds, decimals allowed, 0 to 4 hours. Returned in ms.
static bool parseSeconds(const std::string &s, long long &ms)
{
    const char *str = s.c_str();
    char *end = nullptr;
    errno = 0;
    double v = std::strtod(str, &end);
    if (end == str || errno == ERANGE || !std::isfinite(v) || v < 0 || v > 14400)
    {
        return false;
    }
    ms = (long long)std::llround(v * 1000.0);
    return true;
}

static int clampLevel(int v)
{
    return std::max(0, std::min(200, v));
}

static std::string trimSpaces(const std::string &s)
{
    size_t b = s.find_first_not_of(" \t\r\n");
    if (b == std::string::npos)
        return "";
    size_t e = s.find_last_not_of(" \t\r\n");
    return s.substr(b, e - b + 1);
}

static std::string jstr(const Json::Value &v)
{
    return v.isString() ? v.asString() : "";
}

class FPPBrightnessZonesPlugin : public FPPPlugins::Plugin, public FPPPlugins::ChannelDataPlugin, public FPPPlugins::APIProviderPlugin
{
public:
    struct Level
    {
        int value = 100;
        long long fadeStart = -1;
        long long fadeEnd = 0;
        int fadeFrom = 100;
        int fadeTo = 100;
        bool fading() const { return fadeStart >= 0; }
        // Where the level is headed: what gets saved, so a restart mid-fade
        // comes back at the end value.
        int target() const { return fading() ? fadeTo : value; }
    };

    struct Zone
    {
        std::string name;
        std::string rangesSpec;
        std::string modelsSpec;
        bool followMaster = true; // false: the zone ignores the Master level
        Level level;
        std::vector<Range> channels; // merged, from ranges and models
        uint32_t owned = 0;          // output channels this zone actually controls
        uint8_t map[256];
        bool identity = true;
    };

    enum class Op
    {
        Set,
        Adjust,
        Fade
    };

    static constexpr const char *MASTER = "Master";
    static constexpr const char *API_ROOT = "/BrightnessZones";
    static constexpr const char *API_NAMES = "/BrightnessZoneNames";
    static constexpr const char *API_CONFIG = "/BrightnessZonesConfig";
    static constexpr const char *MQTT_TOPIC = "/BrightnessZones/#";

    FPPBrightnessZonesPlugin() : FPPPlugins::Plugin("fpp-brightness-zones"), FPPPlugins::ChannelDataPlugin(), FPPPlugins::APIProviderPlugin()
    {
        configFile = FPP_DIR_CONFIG("/plugin.fpp-brightness-zones.json");
        levelsFile = FPP_DIR_CONFIG("/plugin.fpp-brightness-zones-levels.json");

        loadSavedLevels();

        Json::Value defs(Json::objectValue);
        if (FileExists(configFile))
        {
            if (!LoadJsonFromFile(configFile, defs) || !defs.isObject())
            {
                LogErr(VB_PLUGIN, "Brightness Zones: %s could not be read, starting with no zones\n", configFile.c_str());
                defs = Json::Value(Json::objectValue);
            }
        }
        std::string err;
        if (!applyConfig(defs, false, err))
        {
            LogErr(VB_PLUGIN, "Brightness Zones: saved zones are invalid (%s), starting with no zones\n", err.c_str());
            Json::Value empty(Json::objectValue);
            applyConfig(empty, false, err);
        }
        registerCommands();
    }
    virtual ~FPPBrightnessZonesPlugin() {}

    // ------------------------------------------------------------------
    // FPP commands
    // ------------------------------------------------------------------

    class ZoneCommand : public Command
    {
    public:
        ZoneCommand(FPPBrightnessZonesPlugin *p, const std::string &n, const std::string &d, Op o)
            : Command(n, d), plugin(p), op(o)
        {
            args.push_back(CommandArg("zone", "datalist", "Zone (name, wildcard, or Master)")
                               .setContentListUrl("api/plugin-apis/BrightnessZoneNames")
                               .setDefaultValue(MASTER));
            if (op == Op::Adjust)
            {
                args.push_back(CommandArg("adjust", "int", "Adjust by").setRange(-200, 200).setDefaultValue("0"));
            }
            else
            {
                args.push_back(CommandArg("brightness", "int", op == Op::Fade ? "End brightness" : "Brightness").setRange(0, 200).setDefaultValue("100"));
            }
            if (op == Op::Fade)
            {
                args.push_back(CommandArg("duration", "int", "Duration (seconds)").setRange(0, 14400).setDefaultValue("10"));
            }
        }

        virtual std::unique_ptr<Command::Result> run(const std::vector<std::string> &args) override
        {
            std::string zone = args.size() >= 1 ? args[0] : MASTER;
            int value = op == Op::Adjust ? 0 : 100;
            if (args.size() >= 2 && !parseInt(args[1], value))
            {
                return std::make_unique<Command::ErrorResult>("Brightness is not a number");
            }
            if (op != Op::Adjust && (value < 0 || value > 200))
            {
                return std::make_unique<Command::ErrorResult>("Brightness must be 0-200");
            }
            long long ms = 0;
            if (op == Op::Fade && args.size() >= 3 && !parseSeconds(args[2], ms))
            {
                return std::make_unique<Command::ErrorResult>("Fade duration must be 0-14400 seconds");
            }
            std::string result;
            if (!plugin->apply(zone, op, value, ms, false, result))
            {
                return std::make_unique<Command::ErrorResult>(result);
            }
            return std::make_unique<Command::Result>(result);
        }

        FPPBrightnessZonesPlugin *plugin;
        Op op;
    };

    void registerCommands()
    {
        addOwnedCommand(new ZoneCommand(this, "Zone Brightness",
                                        "Set the brightness of a zone (or Master, or every zone matching a wildcard).", Op::Set));
        addOwnedCommand(new ZoneCommand(this, "Zone Brightness Adjust",
                                        "Raise or lower a zone's brightness by an amount.", Op::Adjust));
        addOwnedCommand(new ZoneCommand(this, "Zone Brightness Fade",
                                        "Fade a zone to a brightness over a number of seconds.", Op::Fade));
    }

    void addOwnedCommand(Command *c)
    {
        myCommands.push_back(c);
        CommandManager::INSTANCE.addCommand(c);
    }
    void removeOwnedCommands()
    {
        for (Command *c : myCommands)
        {
            CommandManager::INSTANCE.removeCommand(c);
            delete c;
        }
        myCommands.clear();
    }

    virtual std::function<bool()> shutdown() override
    {
        removeOwnedCommands();
        setWarnings({});
        return nullptr;
    }

    // ------------------------------------------------------------------
    // Changing levels (commands, REST, MQTT, MultiSync all come here)
    // ------------------------------------------------------------------

    // Called with stateLock held. An empty selector or "Master" is the
    // master level; otherwise an exact zone name, or else a wildcard matched
    // against every zone name.
    bool select(const std::string &selIn, bool &master, std::vector<size_t> &idx)
    {
        std::string sel = trimSpaces(selIn);
        master = false;
        idx.clear();
        if (sel.empty() || sameName(sel, MASTER))
        {
            master = true;
            return true;
        }
        for (size_t i = 0; i < zones.size(); i++)
        {
            if (sameName(sel, zones[i].name))
            {
                idx.push_back(i);
                return true;
            }
        }
        if (sel.find_first_of("*?") != std::string::npos)
        {
            for (size_t i = 0; i < zones.size(); i++)
            {
                if (wildcardMatch(sel, zones[i].name))
                    idx.push_back(i);
            }
        }
        return !idx.empty();
    }

    // fromSync: the change came in over MultiSync, so it is not sent on again.
    bool apply(const std::string &sel, Op op, int value, long long fadeMs, bool fromSync, std::string &result)
    {
        std::vector<std::string> syncMsgs;
        {
            std::lock_guard<std::recursive_mutex> l(stateLock);
            bool master = false;
            std::vector<size_t> idx;
            if (!select(sel, master, idx))
            {
                result = "No zone named '" + sel + "'";
                return false;
            }
            long long now = GetTimeMS();
            std::string summary;
            auto doLevel = [&](Level &lv, const std::string &zname)
            {
                if (op == Op::Fade && fadeMs > 0)
                {
                    lv.fadeFrom = lv.value;
                    lv.fadeTo = clampLevel(value);
                    lv.fadeStart = now;
                    lv.fadeEnd = now + fadeMs;
                    syncMsgs.push_back("fade\t" + zname + "\t" + std::to_string(lv.fadeTo) + "\t" + std::to_string(fadeMs));
                }
                else
                {
                    lv.fadeStart = -1;
                    lv.value = clampLevel(op == Op::Adjust ? lv.value + value : value);
                    syncMsgs.push_back("set\t" + zname + "\t" + std::to_string(lv.value));
                }
                if (!summary.empty())
                    summary += ", ";
                summary += zname + "=" + std::to_string(lv.target());
            };
            if (master)
                doLevel(masterLevel, MASTER);
            for (size_t i : idx)
                doLevel(zones[i].level, zones[i].name);
            mapsDirty = true;
            result = (op == Op::Fade && fadeMs > 0 ? "Fading " : "Brightness ") + summary;
        }
        if (!fromSync && multiSync && multiSync->isMultiSyncEnabled())
        {
            for (auto &m : syncMsgs)
                multiSync->SendPluginData(name, (const uint8_t *)m.c_str(), m.size() + 1);
        }
        saveLevels();
        return true;
    }

    // MultiSync from the player: "set\t<zone>\t<value>" or
    // "fade\t<zone>\t<value>\t<ms>". Zones are matched by name, so remotes
    // need zones with the same names (their channels can differ).
    virtual void multiSyncData(const uint8_t *data, int len) override
    {
        if (len <= 0)
            return;
        std::string s((const char *)data, strnlen((const char *)data, len));
        std::vector<std::string> p = split(s, '\t');
        if (p.size() < 3)
            return;
        int value = 0;
        if (!parseInt(p[2], value))
            return;
        std::string result;
        bool ok = false;
        if (p[0] == "set")
        {
            ok = apply(p[1], Op::Set, value, 0, true, result);
        }
        else if (p[0] == "fade" && p.size() >= 4)
        {
            int ms = 0;
            if (!parseInt(p[3], ms) || ms < 0)
                return;
            ok = apply(p[1], Op::Fade, value, ms, true, result);
        }
        if (!ok)
        {
            LogDebug(VB_PLUGIN, "Brightness Zones: MultiSync '%s' ignored: %s\n", s.c_str(), result.c_str());
        }
    }

    // MQTT: <base>/BrightnessZones/<zone> (no zone = Master). Payload is a
    // brightness, "ON" (100) / "OFF" (0), or "<brightness>,<seconds>" to fade.
    void mqttMessage(const std::string &topic, const std::string &payloadIn)
    {
        std::string sel;
        size_t pos = topic.rfind("/BrightnessZones");
        if (pos != std::string::npos)
        {
            sel = topic.substr(pos + strlen("/BrightnessZones"));
            if (!sel.empty() && sel[0] == '/')
                sel = sel.substr(1);
        }
        std::string payload = trimSpaces(payloadIn);
        std::string upper = payload;
        std::transform(upper.begin(), upper.end(), upper.begin(), ::toupper);
        std::string result;
        int value = 0;
        size_t sep = payload.find_first_of(",/ ");
        if (upper == "ON" || upper == "OFF")
        {
            apply(sel, Op::Set, upper == "ON" ? 100 : 0, 0, false, result);
        }
        else if (sep != std::string::npos)
        {
            long long ms = 0;
            if (parseInt(payload.substr(0, sep), value) && parseSeconds(trimSpaces(payload.substr(sep + 1)), ms))
                apply(sel, Op::Fade, value, ms, false, result);
            else
                LogWarn(VB_PLUGIN, "Brightness Zones: ignoring MQTT payload '%s'\n", payload.c_str());
        }
        else if (parseInt(payload, value))
        {
            apply(sel, Op::Set, value, 0, false, result);
        }
        else
        {
            LogWarn(VB_PLUGIN, "Brightness Zones: ignoring MQTT payload '%s'\n", payload.c_str());
        }
    }

    // ------------------------------------------------------------------
    // REST
    // ------------------------------------------------------------------

    static std::vector<std::string> pathPieces(const std::string &path)
    {
        std::vector<std::string> pieces;
        std::istringstream ss(path);
        std::string piece;
        while (std::getline(ss, piece, '/'))
        {
            if (!piece.empty())
                pieces.push_back(piece);
        }
        return pieces;
    }

    static bool iequals(const std::string &a, const std::string &b)
    {
        return a.size() == b.size() && std::equal(a.begin(), a.end(), b.begin(), [](char x, char y)
                                                  { return std::tolower((unsigned char)x) == std::tolower((unsigned char)y); });
    }

    // GET /BrightnessZones                         all levels (JSON)
    // GET /BrightnessZones/<zone>                  that level (text; JSON for a wildcard)
    // GET /BrightnessZones/<zone>/<value>          set
    // GET /BrightnessZones/<zone>/Adjust/<delta>   adjust
    // GET /BrightnessZones/<zone>/Fade/<value>/<seconds>
    void handleLevels(const HttpRequestPtr &req, HttpCallback &&callback)
    {
        std::vector<std::string> pieces = pathPieces(req->path());
        std::vector<std::string> a;
        for (size_t i = 0; i < pieces.size(); i++)
        {
            if (pieces[i] == "BrightnessZones")
            {
                a.assign(pieces.begin() + i + 1, pieces.end());
                break;
            }
        }
        if (a.empty())
        {
            callback(makeStringResponse(statusJson(), 200, "application/json"));
            return;
        }
        const std::string &sel = a[0];
        if (a.size() >= 2)
        {
            Op op = Op::Set;
            int value = 0;
            long long ms = 0;
            bool ok = false;
            if (iequals(a[1], "Fade") && a.size() >= 4)
            {
                op = Op::Fade;
                ok = parseInt(a[2], value) && value >= 0 && value <= 200 && parseSeconds(a[3], ms);
            }
            else if (iequals(a[1], "Adjust") && a.size() >= 3)
            {
                op = Op::Adjust;
                ok = parseInt(a[2], value) && value >= -200 && value <= 200;
            }
            else if (a.size() == 2)
            {
                ok = parseInt(a[1], value) && value >= 0 && value <= 200;
            }
            if (!ok)
            {
                callback(makeStringResponse("Bad request: brightness 0-200, fade seconds 0-14400", 400));
                return;
            }
            std::string result;
            if (!apply(sel, op, value, ms, false, result))
            {
                callback(makeStringResponse(result, 404));
                return;
            }
        }
        std::string body;
        bool json = false;
        if (!levelText(sel, body, json))
        {
            callback(makeStringResponse("No zone named '" + sel + "'", 404));
            return;
        }
        callback(makeStringResponse(body, 200, json ? "application/json" : "text/plain"));
    }

    // One level as text, or several as a JSON object.
    bool levelText(const std::string &sel, std::string &out, bool &json)
    {
        std::lock_guard<std::recursive_mutex> l(stateLock);
        bool master = false;
        std::vector<size_t> idx;
        if (!select(sel, master, idx))
            return false;
        if (master)
        {
            out = std::to_string(masterLevel.value);
            json = false;
        }
        else if (idx.size() == 1 && sel.find_first_of("*?") == std::string::npos)
        {
            out = std::to_string(zones[idx[0]].level.value);
            json = false;
        }
        else
        {
            Json::Value v(Json::objectValue);
            for (size_t i : idx)
                v[zones[i].name] = zones[i].level.value;
            out = SaveJsonToString(v);
            json = true;
        }
        return true;
    }

    static Json::Value levelJson(const Level &lv)
    {
        Json::Value v(Json::objectValue);
        v["brightness"] = lv.value;
        v["target"] = lv.target();
        v["fading"] = lv.fading();
        return v;
    }

    std::string statusJson()
    {
        std::lock_guard<std::recursive_mutex> l(stateLock);
        Json::Value v(Json::objectValue);
        v["master"] = levelJson(masterLevel);
        v["master"]["channels"] = masterOwned;
        v["zones"] = Json::Value(Json::arrayValue);
        for (auto &z : zones)
        {
            Json::Value jz = levelJson(z.level);
            jz["name"] = z.name;
            jz["effective"] = (int)std::lround(effectivePct(z));
            jz["followMaster"] = z.followMaster;
            jz["channels"] = z.owned;
            uint64_t defined = 0;
            for (auto &r : z.channels)
                defined += (uint64_t)r.second - r.first + 1;
            jz["definedChannels"] = (Json::UInt64)defined;
            v["zones"].append(jz);
        }
        v["excludedChannels"] = excludedOwned;
        v["outputsKnown"] = rangesValid;
        return SaveJsonToString(v);
    }

    std::string namesJson()
    {
        std::lock_guard<std::recursive_mutex> l(stateLock);
        Json::Value v(Json::arrayValue);
        v.append(MASTER);
        for (auto &z : zones)
            v.append(z.name);
        return SaveJsonToString(v);
    }

    void handleConfig(const HttpRequestPtr &req, HttpCallback &&callback)
    {
        if (req->method() == drogon::Post || req->method() == drogon::Put)
        {
            Json::Value defs;
            if (!LoadJsonFromString(std::string(req->getBody()), defs) || !defs.isObject())
            {
                callback(makeStringResponse("{\"error\":\"Body must be a JSON object\"}", 400, "application/json"));
                return;
            }
            std::string err;
            if (!applyConfig(defs, true, err))
            {
                Json::Value e(Json::objectValue);
                e["error"] = err;
                callback(makeStringResponse(SaveJsonToString(e), 400, "application/json"));
                return;
            }
        }
        std::string body;
        {
            std::lock_guard<std::recursive_mutex> l(stateLock);
            body = "{\"config\":" + configJson + ",\"resolution\":" + infoJson + "}";
        }
        callback(makeStringResponse(body, 200, "application/json"));
    }

    void unregisterApis() override
    {
        FPPPlugins::unregisterPluginApi(API_ROOT);
        FPPPlugins::unregisterPluginApi(API_NAMES);
        FPPPlugins::unregisterPluginApi(API_CONFIG);
        Events::RemoveCallback(MQTT_TOPIC);
    }
    void registerApis() override
    {
        FPPPlugins::registerPluginApi(
            API_ROOT,
            [this](const HttpRequestPtr &req, HttpCallback &&callback)
            { handleLevels(req, std::move(callback)); },
            {drogon::Get}, true);
        FPPPlugins::registerPluginApi(
            API_NAMES,
            [this](const HttpRequestPtr &req, HttpCallback &&callback)
            { callback(makeStringResponse(namesJson(), 200, "application/json")); },
            {drogon::Get}, false);
        FPPPlugins::registerPluginApi(
            API_CONFIG,
            [this](const HttpRequestPtr &req, HttpCallback &&callback)
            { handleConfig(req, std::move(callback)); },
            {drogon::Get, drogon::Post, drogon::Put}, false);

        std::function<void(const std::string &, const std::string &)> f = [this](const std::string &topic, const std::string &payload)
        { mqttMessage(topic, payload); };
        Events::AddCallback(MQTT_TOPIC, f);
    }

    // ------------------------------------------------------------------
    // The output frame
    // ------------------------------------------------------------------

    virtual void modifyChannelData(int ms, uint8_t *seqData) override
    {
        std::lock_guard<std::recursive_mutex> l(stateLock);
        // Real time, not sequence time: fades run with no sequence playing.
        long long now = GetTimeMS();
        stepFade(masterLevel, now);
        for (auto &z : zones)
            stepFade(z.level, now);
        if (mapsDirty)
            rebuildMaps();
        calcRanges();

        for (auto &s : segments)
        {
            const uint8_t *m;
            if (s.zone < 0)
            {
                if (masterIdentity)
                    continue;
                m = masterMap;
            }
            else
            {
                Zone &z = zones[s.zone];
                if (z.identity)
                    continue;
                m = z.map;
            }
            uint8_t *p = seqData + s.start;
            for (uint32_t i = 0; i < s.count; i++)
                p[i] = m[p[i]];
        }
    }

    // Called with stateLock held.
    void stepFade(Level &lv, long long now)
    {
        if (!lv.fading())
            return;
        int nv;
        if (now >= lv.fadeEnd)
        {
            nv = lv.fadeTo;
            lv.fadeStart = -1;
        }
        else
        {
            double f = double(now - lv.fadeStart) / double(lv.fadeEnd - lv.fadeStart);
            nv = (int)std::lround(lv.fadeFrom + f * (lv.fadeTo - lv.fadeFrom));
        }
        if (nv != lv.value)
        {
            lv.value = nv;
            mapsDirty = true;
        }
    }

    // Same curve as fpp-brightness: linear, but anything that was lit and
    // would round to 0 stays at 1. Returns true for an unchanged map.
    static bool fillMap(uint8_t *map, float pct)
    {
        bool identity = true;
        for (int x = 0; x < 256; x++)
        {
            float b = x * pct / 100.0f;
            int newb = (int)std::round(b);
            if (newb == 0 && b > 0.2f)
                newb = 1;
            if (newb > 255)
                newb = 255;
            map[x] = (uint8_t)newb;
            if (newb != x)
                identity = false;
        }
        return identity;
    }

    // Called with stateLock held. The percentage a zone's channels are scaled by.
    float effectivePct(const Zone &z) const
    {
        return z.followMaster ? masterLevel.value * z.level.value / 100.0f : (float)z.level.value;
    }

    // Called with stateLock held.
    void rebuildMaps()
    {
        masterIdentity = fillMap(masterMap, (float)masterLevel.value);
        for (auto &z : zones)
            z.identity = fillMap(z.map, effectivePct(z));
        mapsDirty = false;
    }

    // Called with stateLock held. Works out which zone (or Master, or
    // nothing) owns each run of output channels. Only redone when the zones
    // or excludes change, or fppd reloads its outputs.
    void calcRanges()
    {
        auto outputRanges = GetOutputRangesSnapshot();
        if (rangesValid && outputRanges == rangesSource)
            return;

        struct Ev
        {
            uint64_t pos;
            int label; // -1 output, 0..n-1 zone, n exclude
            int delta;
        };
        const int EXCL = (int)zones.size();
        std::vector<Ev> ev;
        if (outputRanges)
        {
            for (auto &r : *outputRanges)
            {
                if (r.second == 0)
                    continue;
                ev.push_back({r.first, -1, 1});
                ev.push_back({(uint64_t)r.first + r.second, -1, -1});
            }
        }
        for (int i = 0; i < (int)zones.size(); i++)
        {
            for (auto &r : zones[i].channels)
            {
                ev.push_back({r.first, i, 1});
                ev.push_back({(uint64_t)r.second + 1, i, -1});
            }
        }
        for (auto &r : excludes)
        {
            ev.push_back({r.first, EXCL, 1});
            ev.push_back({(uint64_t)r.second + 1, EXCL, -1});
        }
        std::sort(ev.begin(), ev.end(), [](const Ev &a, const Ev &b)
                  { return a.pos < b.pos; });

        segments.clear();
        for (auto &z : zones)
            z.owned = 0;
        masterOwned = 0;
        excludedOwned = 0;

        std::vector<int> cnt(zones.size() + 1, 0);
        int outCnt = 0;
        size_t k = 0;
        while (k < ev.size())
        {
            uint64_t pos = ev[k].pos;
            while (k < ev.size() && ev[k].pos == pos)
            {
                if (ev[k].label < 0)
                    outCnt += ev[k].delta;
                else
                    cnt[ev[k].label] += ev[k].delta;
                k++;
            }
            if (k >= ev.size() || outCnt <= 0)
                continue;
            uint64_t next = ev[k].pos;
            if (next <= pos)
                continue;
            uint32_t len = (uint32_t)(next - pos);
            int top = -1;
            for (int lbl = EXCL; lbl >= 0; lbl--)
            {
                if (cnt[lbl] > 0)
                {
                    top = lbl;
                    break;
                }
            }
            if (top == EXCL)
            {
                excludedOwned += len;
                continue;
            }
            if (top < 0)
                masterOwned += len;
            else
                zones[top].owned += len;
            if (!segments.empty() && segments.back().zone == top &&
                (uint64_t)segments.back().start + segments.back().count == pos)
            {
                segments.back().count += len;
            }
            else
            {
                segments.push_back({(uint32_t)pos, len, top});
            }
        }
        rangesSource = outputRanges;
        rangesValid = true;
    }

    // ------------------------------------------------------------------
    // Zone definitions
    // ------------------------------------------------------------------

    static bool validZoneName(const std::string &n, std::string &why)
    {
        if (n.empty())
        {
            why = "a zone has no name";
            return false;
        }
        if (n.size() > 64)
        {
            why = "zone name '" + n + "' is longer than 64 characters";
            return false;
        }
        for (char c : n)
        {
            if (c == '/' || c == ',' || c == '*' || c == '?' || (unsigned char)c < 0x20)
            {
                why = "zone name '" + n + "' cannot contain / , * ? or control characters";
                return false;
            }
        }
        if (sameName(n, MASTER))
        {
            why = "'Master' is reserved for the master level";
            return false;
        }
        return true;
    }

    // Validates defs, resolves every zone's channels, then swaps the new
    // zones in, keeping the level (and any running fade) of zones whose name
    // is unchanged. Saves to the config file when save is true.
    bool applyConfig(const Json::Value &defs, bool save, std::string &err)
    {
        std::lock_guard<std::mutex> cg(configLock);

        const Json::Value &jz = defs["zones"];
        if (!jz.isNull() && !jz.isArray())
        {
            err = "'zones' must be a list";
            return false;
        }

        std::vector<Zone> nz;
        Json::Value clean(Json::objectValue);
        clean["zones"] = Json::Value(Json::arrayValue);
        std::vector<std::vector<Range>> zoneRanges;
        if (jz.isArray())
        {
            for (const auto &z : jz)
            {
                if (!z.isObject())
                {
                    err = "each zone must be an object";
                    return false;
                }
                Zone zone;
                zone.name = trimSpaces(jstr(z["name"]));
                if (!validZoneName(zone.name, err))
                    return false;
                for (auto &o : nz)
                {
                    if (sameName(o.name, zone.name))
                    {
                        err = "two zones are named '" + zone.name + "'";
                        return false;
                    }
                }
                zone.rangesSpec = trimSpaces(jstr(z["ranges"]));
                zone.modelsSpec = trimSpaces(jstr(z["models"]));
                // Missing (zones saved before the setting existed) means on.
                zone.followMaster = !z["followMaster"].isBool() || z["followMaster"].asBool();
                std::vector<Range> parsed;
                std::string bad;
                if (!parseRanges(zone.rangesSpec, parsed, bad))
                {
                    err = "zone '" + zone.name + "': invalid channel range '" + bad + "'";
                    return false;
                }
                zoneRanges.push_back(parsed);
                Json::Value cz(Json::objectValue);
                cz["name"] = zone.name;
                cz["ranges"] = zone.rangesSpec;
                cz["models"] = zone.modelsSpec;
                cz["followMaster"] = zone.followMaster;
                clean["zones"].append(cz);
                nz.push_back(zone);
            }
        }
        std::string exRangesSpec = trimSpaces(jstr(defs["excludeRanges"]));
        std::string exModelsSpec = trimSpaces(jstr(defs["excludeModels"]));
        std::vector<Range> newExcludes;
        {
            std::string bad;
            if (!parseRanges(exRangesSpec, newExcludes, bad))
            {
                err = "invalid exclude range '" + bad + "'";
                return false;
            }
        }
        clean["excludeRanges"] = exRangesSpec;
        clean["excludeModels"] = exModelsSpec;

        // Resolve model names against model-overlays.json.
        bool anyModels = !exModelsSpec.empty();
        for (auto &z : nz)
            anyModels |= !z.modelsSpec.empty();
        bool modelsRead = false;
        bool modelsFileExists = false;
        std::vector<ModelDef> models;
        if (anyModels)
            models = loadModels(modelsRead, modelsFileExists);

        std::vector<std::string> warnings;
        Json::Value info(Json::objectValue);
        info["modelsFound"] = modelsRead;
        info["zones"] = Json::Value(Json::arrayValue);
        if (anyModels && !modelsRead)
        {
            warnings.push_back(modelsFileExists
                                   ? "Brightness Zones: the Pixel Overlay Models file could not be read, so zones and excludes defined by model are incomplete. Upload Models from xLights FPP Connect again."
                                   : "Brightness Zones: this FPP has no Pixel Overlay Models, so zones and excludes defined by model are incomplete. Upload Models from xLights FPP Connect.");
        }
        for (size_t i = 0; i < nz.size(); i++)
        {
            Zone &z = nz[i];
            std::vector<Range> ch = zoneRanges[i];
            Json::Value jzi(Json::objectValue);
            jzi["name"] = z.name;
            jzi["models"] = matchModels(z.modelsSpec, models, modelsRead, ch, warnings, "zone '" + z.name + "'");
            z.channels = mergeRanges(ch);
            uint64_t defined = 0;
            for (auto &r : z.channels)
                defined += (uint64_t)r.second - r.first + 1;
            jzi["definedChannels"] = (Json::UInt64)defined;
            if (z.channels.empty())
                warnings.push_back("Brightness Zones: zone '" + bannerText(z.name) + "' has no channels");
            info["zones"].append(jzi);
        }
        info["excludeModels"] = matchModels(exModelsSpec, models, modelsRead, newExcludes, warnings, "the exclude list");
        newExcludes = mergeRanges(newExcludes);
        info["warnings"] = Json::Value(Json::arrayValue);
        for (auto &w : warnings)
        {
            LogWarn(VB_PLUGIN, "%s\n", w.c_str());
            info["warnings"].append(w);
        }

        std::string newConfigJson = SaveJsonToString(clean);
        std::string newInfoJson = SaveJsonToString(info);
        {
            std::lock_guard<std::recursive_mutex> l(stateLock);
            for (auto &z : nz)
            {
                bool kept = false;
                for (auto &o : zones)
                {
                    if (sameName(o.name, z.name))
                    {
                        z.level = o.level;
                        kept = true;
                        break;
                    }
                }
                if (!kept)
                {
                    auto it = pendingLevels.find(nameKey(z.name));
                    z.level.value = it != pendingLevels.end() ? clampLevel(it->second) : 100;
                }
            }
            pendingLevels.clear();
            zones.swap(nz);
            excludes.swap(newExcludes);
            configJson = newConfigJson;
            infoJson = newInfoJson;
            rangesValid = false;
            mapsDirty = true;
        }
        setWarnings(warnings);

        if (save && !SaveJsonToFile(clean, configFile))
        {
            err = "zones applied but could not be saved to " + configFile + "; they will be lost when fppd restarts";
            return false;
        }
        saveLevels();
        return true;
    }

    struct ModelDef
    {
        std::string name;
        int start;
        int count;
    };

    // Channel models from model-overlays.json, read the same way
    // fpp-brightness reads them.
    std::vector<ModelDef> loadModels(bool &read, bool &exists)
    {
        std::vector<ModelDef> models;
        Json::Value root;
        std::string file = FPP_DIR_CONFIG("/model-overlays.json");
        exists = FileExists(file);
        read = false;
        if (exists && LoadJsonFromFile(file, root) && root.isObject() && root["models"].isArray())
        {
            read = true;
            for (const auto &m : root["models"])
            {
                if (!m.isObject() || !m["Name"].isString())
                    continue;
                if (m.isMember("Type") && (!m["Type"].isString() || m["Type"].asString() != "Channel"))
                    continue;
                int start = 0;
                int count = 0;
                if (!jsonInt(m["StartChannel"], start) || !jsonInt(m["ChannelCount"], count))
                    continue;
                if (start < 1 || count < 1 || start > FPPD_MAX_CHANNELS)
                    continue;
                count = std::min(count, FPPD_MAX_CHANNELS - start + 1);
                std::string modelName = m["Name"].asString();
                std::replace(modelName.begin(), modelName.end(), '/', '_');
                models.push_back({trimSpaces(modelName), start, count});
            }
        }
        return models;
    }

    // Adds the channels of every model the comma-separated spec names to
    // out, and returns what each entry matched for the plugin page.
    Json::Value matchModels(const std::string &spec, const std::vector<ModelDef> &models, bool modelsRead,
                            std::vector<Range> &out, std::vector<std::string> &warnings, const std::string &where)
    {
        Json::Value list(Json::arrayValue);
        for (auto &e : split(spec, ','))
        {
            std::string entry = trimSpaces(e);
            if (entry.empty())
                continue;
            Json::Value je(Json::objectValue);
            je["entry"] = entry;
            je["models"] = Json::Value(Json::arrayValue);
            bool exactName = false;
            for (auto &m : models)
            {
                if (sameName(entry, m.name))
                {
                    exactName = true;
                    break;
                }
            }
            for (auto &m : models)
            {
                if (exactName ? sameName(entry, m.name) : wildcardMatch(entry, m.name))
                {
                    out.emplace_back((uint32_t)(m.start - 1), (uint32_t)((int64_t)m.start + m.count - 2));
                    Json::Value jm(Json::objectValue);
                    jm["name"] = m.name;
                    jm["startChannel"] = m.start;
                    jm["channelCount"] = m.count;
                    je["models"].append(jm);
                }
            }
            bool isPattern = entry.find_first_of("*?") != std::string::npos;
            if (modelsRead && je["models"].empty() && !isPattern)
            {
                warnings.push_back("Brightness Zones: no Pixel Overlay Model is named '" + bannerText(entry) + "' (in " + bannerText(where) + ")");
            }
            list.append(je);
        }
        return list;
    }

    void setWarnings(const std::vector<std::string> &warnings)
    {
        for (auto &w : activeWarnings)
        {
            if (std::find(warnings.begin(), warnings.end(), w) == warnings.end())
                WarningHolder::RemoveWarning(w);
        }
        for (auto &w : warnings)
        {
            if (std::find(activeWarnings.begin(), activeWarnings.end(), w) == activeWarnings.end())
                WarningHolder::AddWarning(w);
        }
        activeWarnings = warnings;
    }

    // ------------------------------------------------------------------
    // Saved levels
    // ------------------------------------------------------------------

    static std::string nameKey(std::string n)
    {
        for (auto &c : n)
        {
            if (c == ' ' || c == '/')
                c = '_';
            c = (char)std::tolower((unsigned char)c);
        }
        return n;
    }

    void loadSavedLevels()
    {
        if (!FileExists(levelsFile))
            return;
        Json::Value root;
        if (!LoadJsonFromFile(levelsFile, root) || !root.isObject())
            return;
        int v = 100;
        if (jsonInt(root["master"], v))
            masterLevel.value = clampLevel(v);
        if (root["zones"].isObject())
        {
            for (auto &n : root["zones"].getMemberNames())
            {
                if (jsonInt(root["zones"][n], v))
                    pendingLevels[nameKey(n)] = v;
            }
        }
    }

    // Saved when a level is set or a fade starts (with the fade's end value),
    // never from the output thread, and only when something changed.
    void saveLevels()
    {
        std::lock_guard<std::mutex> sg(saveLock);
        Json::Value v(Json::objectValue);
        {
            std::lock_guard<std::recursive_mutex> l(stateLock);
            v["master"] = masterLevel.target();
            v["zones"] = Json::Value(Json::objectValue);
            for (auto &z : zones)
                v["zones"][z.name] = z.level.target();
        }
        std::string s = SaveJsonToString(v);
        if (s == lastSavedLevels)
            return;
        if (SaveJsonToFile(v, levelsFile))
            lastSavedLevels = s;
        else
            LogErr(VB_PLUGIN, "Brightness Zones: cannot write %s\n", levelsFile.c_str());
    }

    // ------------------------------------------------------------------
    // Helpers carried over from fpp-brightness
    // ------------------------------------------------------------------

    static bool parseRanges(const std::string &str, std::vector<Range> &out, std::string &bad)
    {
        out.clear();
        bad.clear();
        bool ok = true;
        for (auto r : split(str, ','))
        {
            r.erase(std::remove_if(r.begin(), r.end(), ::isspace), r.end());
            if (r.empty())
                continue;
            size_t idx = r.find('-');
            std::string fp = idx == std::string::npos ? r : r.substr(0, idx);
            std::string ep = idx == std::string::npos ? r : r.substr(idx + 1);
            unsigned long long st = 0;
            unsigned long long en = 0;
            bool valid = !fp.empty() && !ep.empty() &&
                         fp.size() <= 10 && ep.size() <= 10 &&
                         fp.find_first_not_of("0123456789") == std::string::npos &&
                         ep.find_first_not_of("0123456789") == std::string::npos;
            if (valid)
            {
                st = std::strtoull(fp.c_str(), nullptr, 10);
                en = std::strtoull(ep.c_str(), nullptr, 10);
                valid = st != 0 && en >= st && en <= UINT32_MAX;
            }
            if (!valid)
            {
                if (ok)
                    bad = r;
                ok = false;
                continue;
            }
            out.emplace_back((uint32_t)(st - 1), (uint32_t)(en - 1));
        }
        return ok;
    }

    static std::vector<Range> mergeRanges(std::vector<Range> r)
    {
        std::sort(r.begin(), r.end());
        std::vector<Range> result;
        for (auto &a : r)
        {
            if (!result.empty() && (uint64_t)a.first <= (uint64_t)result.back().second + 1)
                result.back().second = std::max(result.back().second, a.second);
            else
                result.push_back(a);
        }
        return result;
    }

    static bool jsonInt(const Json::Value &v, int &out)
    {
        if (v.isNumeric() && !v.isBool())
        {
            double d = v.asDouble();
            if (d < INT_MIN || d > INT_MAX)
                return false;
            out = (int)d;
            return true;
        }
        if (v.isString())
        {
            std::string str = v.asString();
            char *end = nullptr;
            errno = 0;
            long l = std::strtol(str.c_str(), &end, 10);
            if (str.empty() || errno || *end != '\0' || l < INT_MIN || l > INT_MAX)
                return false;
            out = (int)l;
            return true;
        }
        return false;
    }

    static std::string bannerText(std::string s)
    {
        s.erase(std::remove_if(s.begin(), s.end(), [](char c)
                               { return c == '<' || c == '>' || c == '&'; }),
                s.end());
        return s;
    }

    static bool sameNameChar(char a, char b)
    {
        if (a == ' ' || a == '/')
            a = '_';
        if (b == ' ' || b == '/')
            b = '_';
        return std::tolower((unsigned char)a) == std::tolower((unsigned char)b);
    }

    static bool sameName(const std::string &a, const std::string &b)
    {
        if (a.size() != b.size())
            return false;
        for (size_t i = 0; i < a.size(); i++)
        {
            if (!sameNameChar(a[i], b[i]))
                return false;
        }
        return true;
    }

    static bool wildcardMatch(const std::string &pattern, const std::string &text)
    {
        size_t p = 0, t = 0, starP = std::string::npos, starT = 0;
        while (t < text.size())
        {
            if (p < pattern.size() && pattern[p] == '*')
            {
                starP = p++;
                starT = t;
            }
            else if (p < pattern.size() && (pattern[p] == '?' || sameNameChar(pattern[p], text[t])))
            {
                p++;
                t++;
            }
            else if (starP != std::string::npos)
            {
                p = starP + 1;
                t = ++starT;
            }
            else
            {
                return false;
            }
        }
        while (p < pattern.size() && pattern[p] == '*')
            p++;
        return p == pattern.size();
    }

    // ------------------------------------------------------------------
    // State
    // ------------------------------------------------------------------

    struct Segment
    {
        uint32_t start;
        uint32_t count;
        int zone; // -1 = Master only
    };

    std::string configFile;
    std::string levelsFile;
    std::vector<Command *> myCommands;

    std::mutex configLock; // serialises applyConfig()
    std::mutex saveLock;   // serialises saveLevels()

    // Everything below is guarded by stateLock; the output thread reads it
    // every frame.
    std::recursive_mutex stateLock;
    Level masterLevel;
    uint8_t masterMap[256];
    bool masterIdentity = true;
    bool mapsDirty = true;
    std::vector<Zone> zones;
    std::vector<Range> excludes;
    std::vector<Segment> segments;
    bool rangesValid = false;
    std::shared_ptr<const std::vector<std::pair<uint32_t, uint32_t>>> rangesSource;
    uint32_t masterOwned = 0;
    uint32_t excludedOwned = 0;
    std::string configJson = "{}";
    std::string infoJson = "{}";
    std::map<std::string, int> pendingLevels; // from the levels file, until zones exist

    std::string lastSavedLevels;              // saveLock
    std::vector<std::string> activeWarnings; // configLock
};

FPP_PLUGIN_SUPPORTS_UNLOAD()

extern "C"
{
    FPPPlugins::Plugin *createPlugin()
    {
        return new FPPBrightnessZonesPlugin();
    }
}
