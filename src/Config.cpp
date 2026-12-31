#include "Config.h"

#include "Json.h"
#include "Utils.h"

#include <algorithm>
#include <cmath>
#include <cstdio>

namespace ld
{

namespace
{
constexpr struct
{
    const char* key;
    COLORREF DigitalClockColors::* color;
} kDigitalClockColorFields[] = {
    {"background", &DigitalClockColors::background},
    {"glow", &DigitalClockColors::glow},
    {"border", &DigitalClockColors::border},
    {"divider", &DigitalClockColors::divider},
    {"hours", &DigitalClockColors::hours},
    {"minutes", &DigitalClockColors::minutes},
};
}

std::wstring Config::Directory()
{
    return GetAppDataDir();
}

std::wstring Config::FilePath()
{
    return GetAppDataDir() + L"\\config.json";
}

DockConfig Config::Load()
{
    DockConfig config;

    const std::wstring path = FilePath();

    FILE* file = _wfopen(path.c_str(), L"rb");
    if (!file)
    {
        return config;
    }

    fseek(file, 0, SEEK_END);
    const long size = ftell(file);
    fseek(file, 0, SEEK_SET);

    std::string text;
    if (size > 0)
    {
        text.resize(static_cast<size_t>(size));
        const size_t read = fread(text.data(), 1, text.size(), file);
        text.resize(read);
    }

    fclose(file);

    if (text.empty())
    {
        return config;
    }

    const json::ParseResult result = json::Parse(text);
    if (!result.ok || !result.value.IsObject())
    {
        return config;
    }

    const json::Value& root = result.value;
    const json::Value* iconScaleDefaultsVersion = root.Find("iconScaleDefaultsVersion");
    const bool legacyIconScaleDefaults =
        !iconScaleDefaultsVersion || iconScaleDefaultsVersion->AsInt(1) < 2;

    if (const json::Value* v = root.Find("iconSize"))
    {
        config.settings.iconSize = v->AsInt(config.settings.iconSize);
    }



    if (const json::Value* v = root.Find("overallScale"))
    {
        config.settings.overallScale = ClampF(
            static_cast<float>(v->AsDouble(config.settings.overallScale)),
            0.5f, 1.5f);
    }

    if (const json::Value* v = root.Find("autoHide"))
    {
        config.settings.autoHide = v->AsBool(config.settings.autoHide);
    }
    if (const json::Value* v = root.Find("floatingMode"))
    {
        config.settings.floatingMode = v->AsBool(config.settings.floatingMode);
    }
    if (config.settings.floatingMode)
    {
        config.settings.autoHide = false;
    }
    if (const json::Value* v = root.Find("dockPosition"))
    {
        config.settings.dockPosition =
            std::clamp(static_cast<float>(v->AsDouble(config.settings.dockPosition)),
                       0.0f, 1.0f);
    }
    if (const json::Value* v = root.Find("dockEdgeOffset"))
    {
        config.settings.dockEdgeOffset =
            std::clamp(v->AsInt(config.settings.dockEdgeOffset), 0, 160);
    }

    if (const json::Value* v = root.Find("autoHideDelayMs"))
    {
        config.settings.autoHideDelayMs = (std::clamp)(
            v->AsInt(config.settings.autoHideDelayMs), 0, 5000);
    }

    if (const json::Value* v = root.Find("autoHideAnimationMs"))
    {
        config.settings.autoHideAnimationMs = std::clamp(
            v->AsInt(config.settings.autoHideAnimationMs), 0, 1000);
    }
    else if (const json::Value* v = root.Find("autoHideSpeed"))
    {
        // Migrate the old spring-frequency multiplier to an intuitive
        // duration while retaining the closest approximate feel.
        const float legacy = ClampF(
            static_cast<float>(v->AsDouble(0.64)), 0.1f, 2.0f);
        config.settings.autoHideAnimationMs = std::clamp(
            static_cast<int>(std::lround(60.0f / legacy)), 0, 1000);
    }

    if (const json::Value* v = root.Find("hideIndicatorColor"))
    {
        const std::wstring color = Utf8ToWide(v->AsString());
        if (!color.empty())
        {
            config.settings.hideIndicatorColor = color;
        }
    }

    if (const json::Value* v = root.Find("hideIndicatorOpacity"))
    {
        config.settings.hideIndicatorOpacity = ClampF(
            static_cast<float>(v->AsDouble(config.settings.hideIndicatorOpacity)),
            0.0f, 1.0f);
    }

    if (const json::Value* v = root.Find("notifyAttention"))
    {
        config.settings.notifyAttention = v->AsBool(config.settings.notifyAttention);
    }
    if (const json::Value* v = root.Find("showUnreadBadges"))
    {
        config.settings.showUnreadBadges = v->AsBool(config.settings.showUnreadBadges);
    }
    if (const json::Value* v = root.Find("multiWindowDots"))
    {
        config.settings.multiWindowDots = v->AsBool(config.settings.multiWindowDots);
    }
    if (const json::Value* v = root.Find("liquidGlassRim"))
    {
        config.settings.liquidGlassRim = v->AsBool(config.settings.liquidGlassRim);
    }
    if (const json::Value* v = root.Find("showOverFullscreen"))
    {
        config.settings.showOverFullscreen = v->AsBool(config.settings.showOverFullscreen);
    }
    if (const json::Value* v = root.Find("fullscreenExclusions"))
    {
        config.settings.fullscreenExclusions = Utf8ToWide(v->AsString());
    }
    if (const json::Value* v = root.Find("genieMinimize"))
    {
        config.settings.genieMinimize = v->AsBool(config.settings.genieMinimize);
    }

    if (const json::Value* v = root.Find("searchHotkey"))
    {
        config.settings.searchHotkey = Utf8ToWide(v->AsString());
    }

    if (const json::Value* v = root.Find("blockBottomTaskbar"))
    {
        config.settings.blockBottomTaskbar = v->AsBool(config.settings.blockBottomTaskbar);
    }

    if (const json::Value* v = root.Find("trayCornerHotzone"))
    {
        config.settings.trayCornerHotzone = v->AsBool(config.settings.trayCornerHotzone);
    }

    if (const json::Value* v = root.Find("launchAtStartup"))
    {
        config.settings.launchAtStartup = v->AsBool(config.settings.launchAtStartup);
    }

    if (const json::Value* v = root.Find("startButtonSystemMenu"))
    {
        config.settings.startButtonSystemMenu =
            v->AsBool(config.settings.startButtonSystemMenu);
    }

    if (const json::Value* v = root.Find("dockAppsInitialized"))
    {
        config.settings.dockAppsInitialized = v->AsBool(config.settings.dockAppsInitialized);
    }

    if (const json::Value* v = root.Find("trashAppInitialized"))
    {
        config.settings.trashAppInitialized = v->AsBool(config.settings.trashAppInitialized);
    }
    if (const auto* v = root.Find("downloadsInitialized"))
        config.settings.downloadsInitialized = v->AsBool(false);
    if (const auto* v = root.Find("downloadDisplay"))
        config.settings.downloadDisplay = std::clamp(v->AsInt(2), 0, 2);
    if (const auto* v = root.Find("downloadStackPaper"))
        config.settings.downloadStackPaper = v->AsBool(true);
    if (const auto* folders = root.Find("downloadFolders"); folders && folders->IsArray())
    {
        for (const auto& value : folders->Items())
        {
            auto path = Utf8ToWide(value.AsString());
            if (!path.empty()) config.settings.downloadFolders.push_back(std::move(path));
        }
    }

    if (const json::Value* v = root.Find("trayAppInitialized"))
    {
        config.settings.trayAppInitialized = v->AsBool(config.settings.trayAppInitialized);
    }

    if (const json::Value* v = root.Find("builtInPlatesInitialized"))
    {
        config.settings.builtInPlatesInitialized =
            v->AsBool(config.settings.builtInPlatesInitialized);
    }

    if (const json::Value* v = root.Find("clockAnalog"))
    {
        config.settings.clockAnalog = v->AsBool(config.settings.clockAnalog);
    }

    if (const auto* v = root.Find("clockWide"))
        config.settings.clockWide = v->AsBool(false);
    if (const json::Value* v = root.Find("clockDigitWeight"))
    {
        config.settings.clockDigitWeight = std::clamp(
            static_cast<int>(v->AsInt(config.settings.clockDigitWeight)), 0, 2);
    }
    if (const json::Value* v = root.Find("clockAutoColor"))
    {
        config.settings.clockAutoColor = v->AsBool(config.settings.clockAutoColor);
    }
    if (const json::Value* themes = root.Find("clockThemes"))
    {
        const auto& items = themes->Items();
        for (size_t i = 0; i < config.settings.clockThemes.size() && i < items.size(); ++i)
        {
            const json::Value& t = items[i];
            auto& dst = config.settings.clockThemes[i];
            if (const json::Value* v = t.Find("startMinute"))
                dst.startMinute = std::clamp(static_cast<int>(v->AsInt(dst.startMinute)), 0, 1439);
            if (const json::Value* v = t.Find("top"))
                dst.top = ColorRefOf(Utf8ToWide(v->AsString()), dst.top);
            if (const json::Value* v = t.Find("useMiddle"))
                dst.useMiddle = v->AsBool(dst.useMiddle);
            if (const json::Value* v = t.Find("middle"))
                dst.middle = ColorRefOf(Utf8ToWide(v->AsString()), dst.middle);
            if (const json::Value* v = t.Find("bottom"))
                dst.bottom = ColorRefOf(Utf8ToWide(v->AsString()), dst.bottom);
            if (const json::Value* v = t.Find("text"))
                dst.text = ColorRefOf(Utf8ToWide(v->AsString()), dst.text);
            if (const json::Value* v = t.Find("border"))
                dst.border = ColorRefOf(Utf8ToWide(v->AsString()), dst.border);
        }
    }
    if (const json::Value* colors = root.Find("digitalClockColors"))
    {
        for (const auto& [key, field] : kDigitalClockColorFields)
        {
            if (const json::Value* value = colors->Find(key))
            {
                auto& color = config.settings.digitalClockColors.*field;
                color = ColorRefOf(Utf8ToWide(value->AsString()), color);
            }
        }
        if (const json::Value* v = colors->Find("dividerOpacity"))
        {
            config.settings.digitalClockColors.dividerOpacity = ClampF(
                static_cast<float>(v->AsDouble(
                    config.settings.digitalClockColors.dividerOpacity)),
                0.0f, 1.0f);
        }
    }
    if (const json::Value* ac = root.Find("analogClockColors"))
    {
        auto& dst = config.settings.analogClockColors;
        if (const json::Value* v = ac->Find("top"))
            dst.top = ColorRefOf(Utf8ToWide(v->AsString()), dst.top);
        if (const json::Value* v = ac->Find("customBottom"))
            dst.customBottom = v->AsBool(dst.customBottom);
        if (const json::Value* v = ac->Find("gradientStyle"))
            dst.gradientStyle = std::clamp(static_cast<int>(v->AsInt(dst.gradientStyle)), 0, 5);
        if (const json::Value* v = ac->Find("bottom"))
            dst.bottom = ColorRefOf(Utf8ToWide(v->AsString()), dst.bottom);
        if (const json::Value* v = ac->Find("ink"))
            dst.ink = ColorRefOf(Utf8ToWide(v->AsString()), dst.ink);
        if (const json::Value* v = ac->Find("secondHand"))
            dst.secondHand = ColorRefOf(Utf8ToWide(v->AsString()), dst.secondHand);
        if (const json::Value* v = ac->Find("border"))
            dst.border = ColorRefOf(Utf8ToWide(v->AsString()), dst.border);
        if (const json::Value* v = ac->Find("opacity"))
            dst.opacity = ClampF(static_cast<float>(v->AsDouble(dst.opacity)), 0.0f, 1.0f);
        if (const json::Value* v = ac->Find("borderOpacity"))
            dst.borderOpacity = ClampF(static_cast<float>(v->AsDouble(dst.borderOpacity)), 0.0f, 1.0f);
        if (const json::Value* v = ac->Find("showSecondHand"))
            dst.showSecondHand = v->AsBool(dst.showSecondHand);
    }
    if (const json::Value* v = root.Find("searchGlyphColor"))
    {
        config.settings.searchGlyphColor = ColorRefOf(
            Utf8ToWide(v->AsString()), config.settings.searchGlyphColor);
    }
    if (const json::Value* v = root.Find("controlCenterGlyphColor"))
    {
        config.settings.controlCenterGlyphColor = ColorRefOf(
            Utf8ToWide(v->AsString()), config.settings.controlCenterGlyphColor);
    }
    if (const json::Value* v = root.Find("trashEmptyIconFile"))
    {
        config.settings.trashEmptyIconFile = Utf8ToWide(v->AsString());
    }
    if (const json::Value* v = root.Find("trashFullIconFile"))
    {
        config.settings.trashFullIconFile = Utf8ToWide(v->AsString());
    }

    if (const json::Value* v = root.Find("magnification"))
    {
        config.settings.magnification =
            static_cast<float>(v->AsDouble(config.settings.magnification));
    }

    if (const json::Value* v = root.Find("tooltipOpacity"))
    {
        config.settings.tooltipOpacity = ClampF(
            static_cast<float>(v->AsDouble(config.settings.tooltipOpacity)),
            0.0f, 1.0f);
    }

    if (const json::Value* v = root.Find("tooltipFadeSeconds"))
    {
        config.settings.tooltipFadeSeconds = ClampF(
            static_cast<float>(v->AsDouble(config.settings.tooltipFadeSeconds)),
            0.05f, 1.0f);
    }

    if (const json::Value* v = root.Find("tooltipScaleV2"))
    {
        config.settings.tooltipScale = ClampF(
            static_cast<float>(v->AsDouble(config.settings.tooltipScale)),
            0.5f, 2.0f);
    }
    else if (const json::Value* v = root.Find("tooltipScale"))
    {
        // Normalize the user's previous 80% setting to the new 100% baseline.
        config.settings.tooltipScale = ClampF(
            static_cast<float>(v->AsDouble(0.8)) / 0.8f,
            0.5f, 2.0f);
    }

    if (const json::Value* v = root.Find("englishLanguage"))
    {
        config.settings.englishLanguage = v->AsBool(false);
    }

    if (const json::Value* v = root.Find("tooltipCornerRadius"))
    {
        config.settings.tooltipCornerRadius = ClampF(
            static_cast<float>(v->AsDouble(
                config.settings.tooltipCornerRadius)), 0.0f, 40.0f);
    }

    if (const json::Value* background = root.Find("background"))
    {
        if (const json::Value* v = background->Find("frostedGlass"))
        {
            config.settings.frostedGlass = v->AsBool(config.settings.frostedGlass);
        }

        if (const json::Value* v = background->Find("opacity"))
        {
            config.settings.backgroundOpacity =
                static_cast<float>(v->AsDouble(config.settings.backgroundOpacity));
        }

        if (const json::Value* v = background->Find("cornerRadius"))
        {
            config.settings.cornerRadius =
                static_cast<float>(v->AsDouble(config.settings.cornerRadius));
        }

        if (const json::Value* v = background->Find("borderOpacity"))
        {
            config.settings.borderOpacity =
                static_cast<float>(v->AsDouble(config.settings.borderOpacity));
        }

        if (const json::Value* v = background->Find("shadowOpacity"))
        {
            config.settings.shadowOpacity =
                static_cast<float>(v->AsDouble(config.settings.shadowOpacity));
        }

        if (const json::Value* v = background->Find("top"))
        {
            config.settings.backgroundTop = Utf8ToWide(v->AsString());
        }

        if (const json::Value* v = background->Find("bottom"))
        {
            config.settings.backgroundBottom = Utf8ToWide(v->AsString());
        }
    }

    // Migration: the old format had a global "enabled" switch for the plate.
    // That switch now lives on every icon, so remember the old value and use
    // it as the default for entries that carry no explicit one.
    bool plateEnabledDefault = true;

    if (const json::Value* backdrop = root.Find("iconBackdrop"))
    {
        if (const json::Value* v = backdrop->Find("enabled"))
        {
            plateEnabledDefault = v->AsBool(plateEnabledDefault);
        }

        if (const json::Value* v = backdrop->Find("cornerRadius"))
        {
            config.settings.backdrop.cornerRadius =
                static_cast<float>(v->AsDouble(config.settings.backdrop.cornerRadius));
        }

        if (const json::Value* v = backdrop->Find("opacity"))
        {
            config.settings.backdrop.opacity =
                static_cast<float>(v->AsDouble(config.settings.backdrop.opacity));
        }

        if (const json::Value* v = backdrop->Find("strokeWidth"))
        {
            config.settings.backdrop.strokeWidth = ClampF(
                static_cast<float>(v->AsDouble(config.settings.backdrop.strokeWidth)),
                0.0f, 4.0f);
        }

        if (const json::Value* v = backdrop->Find("strokeOpacity"))
        {
            config.settings.backdrop.strokeOpacity = ClampF(
                static_cast<float>(v->AsDouble(config.settings.backdrop.strokeOpacity)),
                0.0f, 1.0f);
        }

        if (const json::Value* v = backdrop->Find("iconScale"))
        {
            config.settings.backdrop.iconScale =
                static_cast<float>(v->AsDouble(config.settings.backdrop.iconScale));
            if (legacyIconScaleDefaults
                && std::fabs(config.settings.backdrop.iconScale - 0.8f) < 0.0001f)
            {
                config.settings.backdrop.iconScale = IconBackdrop{}.iconScale;
            }
        }

        if (const json::Value* v = backdrop->Find("top"))
        {
            config.settings.backdrop.top = Utf8ToWide(v->AsString());
        }

        if (const json::Value* v = backdrop->Find("customBottom"))
        {
            config.settings.backdrop.customBottom =
                v->AsBool(config.settings.backdrop.customBottom);
        }

        if (const json::Value* v = backdrop->Find("gradientStyle"))
        {
            config.settings.backdrop.gradientStyle = std::clamp(
                v->AsInt(config.settings.backdrop.gradientStyle), 0, 5);
        }

        if (const json::Value* v = backdrop->Find("bottom"))
        {
            config.settings.backdrop.bottom = Utf8ToWide(v->AsString());
        }

        if (const json::Value* v = backdrop->Find("strokeColor"))
        {
            config.settings.backdrop.strokeColor = Utf8ToWide(v->AsString());
        }
    }

    if (const json::Value* v = root.Find("panelMode"))
    {
        const std::wstring mode = Utf8ToWide(v->AsString("fixed"));

        if (EqualsIgnoreCase(mode, L"elastic"))
        {
            config.settings.panelMode = PanelMode::Elastic;
        }
        else if (EqualsIgnoreCase(mode, L"static")
                 || EqualsIgnoreCase(mode, L"none"))
        {
            config.settings.panelMode = PanelMode::Static;
        }
        else
        {
            config.settings.panelMode = PanelMode::Fixed;
        }
    }

    if (const json::Value* v = root.Find("dockEdge"))
    {
        const std::wstring edge = Utf8ToWide(v->AsString("bottom"));
        if (EqualsIgnoreCase(edge, L"top"))
            config.settings.dockEdge = DockEdge::Top;
        else if (EqualsIgnoreCase(edge, L"left"))
            config.settings.dockEdge = DockEdge::Left;
        else if (EqualsIgnoreCase(edge, L"right"))
            config.settings.dockEdge = DockEdge::Right;
        else
            config.settings.dockEdge = DockEdge::Bottom;
    }

    if (const json::Value* v = root.Find("monitor"))
    {
        config.settings.monitor = Utf8ToWide(v->AsString());
    }

    if (const auto* value = root.Find("spotlight"))
    {
        auto& options = config.search;
        if (auto v = value->Find("engine")) options.engine = std::clamp(v->AsInt(0), 0, web::kEngines - 1);
        if (auto v = value->Find("apps")) options.apps = v->AsBool(true);
        if (auto v = value->Find("web")) options.web = v->AsBool(true);
        if (auto v = value->Find("suggestions")) options.suggestions = v->AsBool(true);
        if (auto v = value->Find("types"))
            for (size_t i = 0; i < kFileKinds && i < v->Items().size(); ++i)
                options.types[i] = v->Items()[i].AsBool(true);
        if (auto v = value->Find("excluded"); v && v->IsArray())
        {
            options.excluded.clear();
            for (const auto& item : v->Items())
            {
                auto path = SearchDirectory(Utf8ToWide(item.AsString()));
                if (!path.empty()) options.excluded.push_back(std::move(path));
            }
        }
    }

    if (const json::Value* hidden = root.Find("launcherHidden"))
    {
        for (const json::Value& entry : hidden->Items())
        {
            const std::wstring value = Utf8ToWide(entry.AsString());
            if (!value.empty())
            {
                config.launcherHidden.push_back(value);
            }
        }
    }

    if (const json::Value* pins = root.Find("launcherPins"))
    {
        for (const json::Value& pin : pins->Items())
        {
            const std::wstring value = Utf8ToWide(pin.AsString());
            if (!value.empty())
            {
                config.launcherPins.push_back(value);
            }
        }
    }

    if (const json::Value* apps = root.Find("apps"))
    {
        for (const json::Value& entry : apps->Items())
        {
            if (!entry.IsObject())
            {
                continue;
            }

            AppEntry item;
            item.id = Utf8ToWide(entry.Find("id")
                ? entry.Find("id")->AsString() : std::string());
            item.name = Utf8ToWide(entry.Find("name")
                ? entry.Find("name")->AsString() : std::string());
            item.targetPath = Utf8ToWide(entry.Find("targetPath")
                ? entry.Find("targetPath")->AsString() : std::string());
            item.resolvedPath = Utf8ToWide(entry.Find("resolvedPath")
                ? entry.Find("resolvedPath")->AsString() : std::string());
            item.arguments = Utf8ToWide(entry.Find("arguments")
                ? entry.Find("arguments")->AsString() : std::string());
            item.processName = Utf8ToWide(entry.Find("processName")
                ? entry.Find("processName")->AsString() : std::string());
            item.appUserModelId = Utf8ToWide(entry.Find("appUserModelId")
                ? entry.Find("appUserModelId")->AsString() : std::string());
            item.iconFile = Utf8ToWide(entry.Find("icon")
                ? entry.Find("icon")->AsString() : std::string());

            item.isCollection = entry.Find("isCollection")
                ? entry.Find("isCollection")->AsBool(false) : false;
            item.collectionIsFolder = entry.Find("collectionIsFolder")
                ? entry.Find("collectionIsFolder")->AsBool(false) : false;
            if (item.isCollection)
            {
                auto& colors = item.collectionColors;
                if (const auto* color = entry.Find("collectionMenuColor"))
                    colors.menu = Utf8ToWide(color->AsString());
                if (const auto* color = entry.Find("collectionPlaceholderColor"))
                    colors.placeholder = Utf8ToWide(color->AsString());
                auto opacity = [&entry](const char* key, float fallback)
                {
                    const auto* value = entry.Find(key);
                    return value ? ClampF(static_cast<float>(value->AsDouble(fallback)),
                                          0.0f, 1.0f) : fallback;
                };
                colors.menuOpacity = opacity("collectionMenuOpacity", colors.menuOpacity);
                colors.placeholderOpacity = opacity("collectionPlaceholderOpacity",
                                                    colors.placeholderOpacity);
            }
            if (const json::Value* colItems = entry.Find("collectionItems"))
            {
                for (const json::Value& sub : colItems->Items())
                {
                    if (!sub.IsObject())
                    {
                        continue;
                    }
                    CollectionEntry subEntry;
                    subEntry.name = Utf8ToWide(sub.Find("name")
                        ? sub.Find("name")->AsString() : std::string());
                    subEntry.path = Utf8ToWide(sub.Find("path")
                        ? sub.Find("path")->AsString() : std::string());
                    subEntry.resolvedPath = Utf8ToWide(sub.Find("resolvedPath")
                        ? sub.Find("resolvedPath")->AsString() : std::string());
                    subEntry.arguments = Utf8ToWide(sub.Find("arguments")
                        ? sub.Find("arguments")->AsString() : std::string());
                    subEntry.appUserModelId = Utf8ToWide(sub.Find("appUserModelId")
                        ? sub.Find("appUserModelId")->AsString() : std::string());
                    subEntry.iconFile = Utf8ToWide(sub.Find("icon")
                        ? sub.Find("icon")->AsString() : std::string());
                    if (!subEntry.path.empty())
                    {
                        item.collectionItems.push_back(std::move(subEntry));
                    }
                }
            }

            // Per entry plate look. The corner radius is global and is not
            // read here; a missing "enabled" inherits the old global switch.
            if (const json::Value* plate = entry.Find("plate"))
            {
                auto readFloat = [plate](const char* key, float fallback)
                {
                    return plate->Find(key)
                        ? static_cast<float>(plate->Find(key)->AsDouble(fallback))
                        : fallback;
                };

                item.plate.enabled = plate->Find("enabled")
                    ? plate->Find("enabled")->AsBool(item.plate.enabled)
                    : plateEnabledDefault;

                if (const json::Value* v = plate->Find("custom"))
                {
                    item.plate.custom = v->AsBool(false);
                }

                item.plate.iconScale = readFloat("iconScale",
                                                 item.plate.iconScale);

                if (plate->Find("opacity"))
                {
                    item.plate.opacity = ClampF(
                        static_cast<float>(plate->Find("opacity")->AsDouble(
                            item.plate.opacity)), 0.0f, 1.0f);
                }

                // Legacy entries only carried "bottom" when the user had
                // actually set a second colour, so its presence implies the
                // custom switch.
                item.plate.customBottom = plate->Find("customBottom")
                    ? plate->Find("customBottom")->AsBool(item.plate.customBottom)
                    : plate->Find("bottom") != nullptr;

                if (plate->Find("top"))
                {
                    item.plate.top = Utf8ToWide(plate->Find("top")->AsString());
                }

                if (plate->Find("bottom"))
                {
                    item.plate.bottom =
                        Utf8ToWide(plate->Find("bottom")->AsString());
                }

                if (plate->Find("gradientStyle"))
                {
                    item.plate.gradientStyle = std::clamp(
                        plate->Find("gradientStyle")->AsInt(item.plate.gradientStyle),
                        0, 5);
                }

                if (plate->Find("strokeColor"))
                {
                    item.plate.strokeColor =
                        Utf8ToWide(plate->Find("strokeColor")->AsString());
                }

                if (plate->Find("strokeOpacity"))
                {
                    item.plate.strokeOpacity = ClampF(
                        static_cast<float>(plate->Find("strokeOpacity")->AsDouble(
                            item.plate.strokeOpacity)), 0.0f, 1.0f);
                }

                // Legacy migration: infer whether this icon had custom styling
                // when upgrading from configs saved before "custom" existed.
                if (!plate->Find("custom"))
                {
                    const bool defaultTop =
                        item.plate.top.empty()
                        || EqualsIgnoreCase(item.plate.top, L"#BABABA")
                        || EqualsIgnoreCase(item.plate.top, L"#FFFFFF");
                    const bool defaultBot =
                        !item.plate.customBottom
                        || EqualsIgnoreCase(item.plate.bottom, L"#676E76")
                        || EqualsIgnoreCase(item.plate.bottom, L"#EBEBEB");
                    const bool hasCustomLook =
                        item.plate.iconScale > 0.0f
                        || item.plate.opacity >= 0.0f
                        || item.plate.gradientStyle != 0
                        || !item.plate.strokeColor.empty()
                        || item.plate.strokeOpacity >= 0.0f
                        || !defaultTop
                        || !defaultBot;
                    item.plate.custom = hasCustomLook;
                }
            }

            const bool isBuiltIn = item.id == L"__lightdock_start"
                || item.id == L"__lightdock_search"
                || item.id == L"__lightdock_clock"
                || item.id == L"__lightdock_downloads"
                || item.id == L"__lightdock_trash"
                || item.id == L"__lightdock_tray"
                || item.id == L"__lightdock_settings"
                || item.id == L"__lightdock_explorer"
                || item.id == L"__lightdock_ime";
            if (isBuiltIn)
            {
                config.apps.push_back(std::move(item));
                continue;
            }

            if (item.isCollection)
            {
                if (item.id.empty())
                {
                    item.id = MakeStableId(L"collection:" + item.targetPath + L":" + item.name);
                }
                if (item.name.empty())
                {
                    item.name = L"合集";
                }
                config.apps.push_back(std::move(item));
                continue;
            }

            if (item.targetPath.empty())
            {
                continue;
            }

            // Earlier versions stored the automatic pin ratio as an override.
            if (legacyIconScaleDefaults
                && std::fabs(item.plate.iconScale - 0.85f) < 0.0001f)
            {
                item.plate.iconScale = 0.0f;
            }

            if (item.id.empty())
            {
                item.id = MakeStableId(item.targetPath);
            }

            if (item.resolvedPath.empty())
            {
                item.resolvedPath = item.targetPath;
            }

            if (item.processName.empty())
            {
                item.processName = GetFileName(item.resolvedPath);
            }

            if (item.name.empty())
            {
                item.name = GetFileStem(item.resolvedPath);
            }

            if (item.iconFile.empty())
            {
                item.iconFile = item.id + L".png";
            }

            config.apps.push_back(std::move(item));
        }
    }

    return config;
}

bool Config::Save(const DockConfig& config)
{
    EnsureDirectoryExists(Directory());
    EnsureDirectoryExists(GetIconCacheDir());

    json::Value root(json::Value::Type::Object);

    root.Set("iconScaleDefaultsVersion", json::Value(2));
    root.Set("iconSize", json::Value(config.settings.iconSize));
    root.Set("iconSpacing", json::Value(config.settings.iconSpacing));
    root.Set("overallScale",
             json::Value(static_cast<double>(config.settings.overallScale)));
    root.Set("autoHide", json::Value(config.settings.autoHide));
    root.Set("floatingMode", json::Value(config.settings.floatingMode));
    root.Set("dockPosition", json::Value(config.settings.dockPosition));
    root.Set("dockEdgeOffset", json::Value(config.settings.dockEdgeOffset));
    root.Set("autoHideDelayMs", json::Value(config.settings.autoHideDelayMs));
    root.Set("autoHideAnimationMs",
             json::Value(config.settings.autoHideAnimationMs));
    root.Set("hideIndicatorColor",
             json::Value(WideToUtf8(config.settings.hideIndicatorColor)));
    root.Set("hideIndicatorOpacity",
             json::Value(static_cast<double>(config.settings.hideIndicatorOpacity)));
    root.Set("notifyAttention",
             json::Value(config.settings.notifyAttention));
    root.Set("showUnreadBadges",
             json::Value(config.settings.showUnreadBadges));
    root.Set("multiWindowDots",
             json::Value(config.settings.multiWindowDots));
    root.Set("liquidGlassRim",
             json::Value(config.settings.liquidGlassRim));
    root.Set("showOverFullscreen",
             json::Value(config.settings.showOverFullscreen));
    root.Set("fullscreenExclusions",
             json::Value(WideToUtf8(config.settings.fullscreenExclusions)));
    root.Set("genieMinimize",
             json::Value(config.settings.genieMinimize));
    root.Set("searchHotkey",
             json::Value(WideToUtf8(config.settings.searchHotkey)));
    root.Set("blockBottomTaskbar",
             json::Value(config.settings.blockBottomTaskbar));
    root.Set("trayCornerHotzone",
             json::Value(config.settings.trayCornerHotzone));
    root.Set("launchAtStartup",
             json::Value(config.settings.launchAtStartup));
    root.Set("startButtonSystemMenu",
             json::Value(config.settings.startButtonSystemMenu));
    root.Set("dockAppsInitialized",
             json::Value(config.settings.dockAppsInitialized));
    root.Set("trashAppInitialized",
             json::Value(config.settings.trashAppInitialized));
    root.Set("downloadsInitialized", json::Value(config.settings.downloadsInitialized));
    json::Value folders(json::Value::Type::Array);
    for (const auto& path : config.settings.downloadFolders)
        folders.PushBack(json::Value(WideToUtf8(path)));
    root.Set("downloadFolders", std::move(folders));
    root.Set("downloadDisplay", json::Value(config.settings.downloadDisplay));
    root.Set("downloadStackPaper", json::Value(config.settings.downloadStackPaper));
    root.Set("trayAppInitialized",
             json::Value(config.settings.trayAppInitialized));
    root.Set("builtInPlatesInitialized",
             json::Value(config.settings.builtInPlatesInitialized));
    root.Set("clockAnalog",
             json::Value(config.settings.clockAnalog));
    root.Set("clockWide", json::Value(config.settings.clockWide));
    root.Set("clockDigitWeight", json::Value(config.settings.clockDigitWeight));
    root.Set("clockAutoColor", json::Value(config.settings.clockAutoColor));
    json::Value themes(json::Value::Type::Array);
    for (const auto& t : config.settings.clockThemes)
    {
        json::Value obj(json::Value::Type::Object);
        obj.Set("startMinute", json::Value(t.startMinute));
        obj.Set("top", json::Value(WideToUtf8(HexOf(t.top))));
        obj.Set("useMiddle", json::Value(t.useMiddle));
        obj.Set("middle", json::Value(WideToUtf8(HexOf(t.middle))));
        obj.Set("bottom", json::Value(WideToUtf8(HexOf(t.bottom))));
        obj.Set("text", json::Value(WideToUtf8(HexOf(t.text))));
        obj.Set("border", json::Value(WideToUtf8(HexOf(t.border))));
        themes.PushBack(std::move(obj));
    }
    root.Set("clockThemes", std::move(themes));
    json::Value clockColors(json::Value::Type::Object);
    for (const auto& [key, field] : kDigitalClockColorFields)
    {
        const auto color = config.settings.digitalClockColors.*field;
        clockColors.Set(key, json::Value(WideToUtf8(HexOf(color))));
    }
    clockColors.Set("dividerOpacity",
                    json::Value(static_cast<double>(
                        config.settings.digitalClockColors.dividerOpacity)));
    root.Set("digitalClockColors", std::move(clockColors));
    {
        const auto& ac = config.settings.analogClockColors;
        json::Value obj(json::Value::Type::Object);
        obj.Set("top", json::Value(WideToUtf8(HexOf(ac.top))));
        obj.Set("customBottom", json::Value(ac.customBottom));
        obj.Set("gradientStyle", json::Value(ac.gradientStyle));
        obj.Set("bottom", json::Value(WideToUtf8(HexOf(ac.bottom))));
        obj.Set("ink", json::Value(WideToUtf8(HexOf(ac.ink))));
        obj.Set("secondHand", json::Value(WideToUtf8(HexOf(ac.secondHand))));
        obj.Set("border", json::Value(WideToUtf8(HexOf(ac.border))));
        obj.Set("opacity", json::Value(static_cast<double>(ac.opacity)));
        obj.Set("borderOpacity", json::Value(static_cast<double>(ac.borderOpacity)));
        obj.Set("showSecondHand", json::Value(ac.showSecondHand));
        root.Set("analogClockColors", std::move(obj));
    }
    root.Set("searchGlyphColor",
             json::Value(WideToUtf8(HexOf(config.settings.searchGlyphColor))));
    root.Set("controlCenterGlyphColor",
             json::Value(WideToUtf8(HexOf(config.settings.controlCenterGlyphColor))));
    if (!config.settings.trashEmptyIconFile.empty())
    {
        root.Set("trashEmptyIconFile",
                 json::Value(WideToUtf8(config.settings.trashEmptyIconFile)));
    }
    if (!config.settings.trashFullIconFile.empty())
    {
        root.Set("trashFullIconFile",
                 json::Value(WideToUtf8(config.settings.trashFullIconFile)));
    }
    root.Set("magnification",
             json::Value(static_cast<double>(config.settings.magnification)));
    root.Set("tooltipOpacity",
             json::Value(static_cast<double>(config.settings.tooltipOpacity)));
    root.Set("tooltipFadeSeconds",
             json::Value(static_cast<double>(config.settings.tooltipFadeSeconds)));
    root.Set("tooltipScaleV2",
             json::Value(static_cast<double>(config.settings.tooltipScale)));
    root.Set("englishLanguage",
             json::Value(config.settings.englishLanguage));
    root.Set("tooltipCornerRadius",
             json::Value(static_cast<double>(
                 config.settings.tooltipCornerRadius)));
    json::Value background(json::Value::Type::Object);
    background.Set("frostedGlass", json::Value(config.settings.frostedGlass));
    background.Set("opacity",
                   json::Value(static_cast<double>(config.settings.backgroundOpacity)));
    background.Set("cornerRadius",
                   json::Value(static_cast<double>(config.settings.cornerRadius)));
    background.Set("borderOpacity",
                   json::Value(static_cast<double>(config.settings.borderOpacity)));
    background.Set("shadowOpacity",
                   json::Value(static_cast<double>(config.settings.shadowOpacity)));

    // Panel background gradient. Written only when customised so a fresh
    // install keeps a minimal config file.
    if (!config.settings.backgroundTop.empty()
        || !config.settings.backgroundBottom.empty())
    {
        background.Set("top",
                       json::Value(WideToUtf8(config.settings.backgroundTop)));
        background.Set("bottom",
                       json::Value(WideToUtf8(config.settings.backgroundBottom)));
    }
    root.Set("background", std::move(background));

    json::Value backdrop(json::Value::Type::Object);
    backdrop.Set("cornerRadius",
                 json::Value(static_cast<double>(config.settings.backdrop.cornerRadius)));
    backdrop.Set("opacity",
                 json::Value(static_cast<double>(config.settings.backdrop.opacity)));
    backdrop.Set("strokeWidth",
                 json::Value(static_cast<double>(config.settings.backdrop.strokeWidth)));
    backdrop.Set("strokeOpacity",
                 json::Value(static_cast<double>(config.settings.backdrop.strokeOpacity)));
    backdrop.Set("iconScale",
                 json::Value(static_cast<double>(config.settings.backdrop.iconScale)));
    backdrop.Set("top", json::Value(WideToUtf8(config.settings.backdrop.top)));
    backdrop.Set("customBottom",
                 json::Value(config.settings.backdrop.customBottom));
    backdrop.Set("gradientStyle",
                 json::Value(config.settings.backdrop.gradientStyle));
    backdrop.Set("bottom",
                 json::Value(WideToUtf8(config.settings.backdrop.bottom)));
    if (!config.settings.backdrop.strokeColor.empty())
    {
        backdrop.Set("strokeColor",
                     json::Value(WideToUtf8(config.settings.backdrop.strokeColor)));
    }
    root.Set("iconBackdrop", std::move(backdrop));

    const char* panelMode = "fixed";
    if (config.settings.panelMode == PanelMode::Elastic)
    {
        panelMode = "elastic";
    }
    else if (config.settings.panelMode == PanelMode::Static)
    {
        panelMode = "static";
    }

    root.Set("panelMode", json::Value(panelMode));

    const char* dockEdge = "bottom";
    switch (config.settings.dockEdge)
    {
    case DockEdge::Top: dockEdge = "top"; break;
    case DockEdge::Left: dockEdge = "left"; break;
    case DockEdge::Right: dockEdge = "right"; break;
    case DockEdge::Bottom: default: break;
    }
    root.Set("dockEdge", json::Value(dockEdge));

    if (!config.settings.monitor.empty())
    {
        root.Set("monitor", json::Value(WideToUtf8(config.settings.monitor)));
    }

    json::Value apps(json::Value::Type::Array);
    for (const AppEntry& item : config.apps)
    {
        json::Value entry(json::Value::Type::Object);
        entry.Set("id", json::Value(WideToUtf8(item.id)));
        entry.Set("name", json::Value(WideToUtf8(item.name)));
        entry.Set("targetPath", json::Value(WideToUtf8(item.targetPath)));
        entry.Set("resolvedPath", json::Value(WideToUtf8(item.resolvedPath)));
        entry.Set("arguments", json::Value(WideToUtf8(item.arguments)));
        entry.Set("processName", json::Value(WideToUtf8(item.processName)));
        if (!item.appUserModelId.empty())
        {
            entry.Set("appUserModelId",
                      json::Value(WideToUtf8(item.appUserModelId)));
        }
        entry.Set("icon", json::Value(WideToUtf8(item.iconFile)));

        if (item.isCollection)
        {
            entry.Set("isCollection", json::Value(true));
            entry.Set("collectionIsFolder", json::Value(item.collectionIsFolder));
            const auto& colors = item.collectionColors;
            if (!colors.menu.empty())
            {
                entry.Set("collectionMenuColor", json::Value(WideToUtf8(colors.menu)));
            }
            entry.Set("collectionMenuOpacity", json::Value(static_cast<double>(colors.menuOpacity)));
            entry.Set("collectionPlaceholderColor", json::Value(WideToUtf8(colors.placeholder)));
            entry.Set("collectionPlaceholderOpacity", json::Value(static_cast<double>(colors.placeholderOpacity)));
            json::Value colItems(json::Value::Type::Array);
            for (const CollectionEntry& sub : item.collectionItems)
            {
                json::Value subObj(json::Value::Type::Object);
                subObj.Set("name", json::Value(WideToUtf8(sub.name)));
                subObj.Set("path", json::Value(WideToUtf8(sub.path)));
                subObj.Set("resolvedPath",
                           json::Value(WideToUtf8(sub.resolvedPath)));
                subObj.Set("arguments", json::Value(WideToUtf8(sub.arguments)));
                if (!sub.appUserModelId.empty())
                {
                    subObj.Set("appUserModelId",
                               json::Value(WideToUtf8(sub.appUserModelId)));
                }
                subObj.Set("icon", json::Value(WideToUtf8(sub.iconFile)));
                colItems.PushBack(std::move(subObj));
            }
            entry.Set("collectionItems", std::move(colItems));
        }

        // Every entry carries its plate block: the state is small and this
        // keeps the on-disk format lossless for the editor.
        {
            json::Value plate(json::Value::Type::Object);
            plate.Set("enabled", json::Value(item.plate.enabled));
            plate.Set("custom", json::Value(item.plate.custom));
            plate.Set("iconScale",
                      json::Value(static_cast<double>(item.plate.iconScale)));
            if (item.plate.opacity >= 0.0f)
            {
                plate.Set("opacity",
                          json::Value(static_cast<double>(item.plate.opacity)));
            }
            plate.Set("customBottom", json::Value(item.plate.customBottom));
            plate.Set("top", json::Value(WideToUtf8(item.plate.top)));
            plate.Set("bottom", json::Value(WideToUtf8(item.plate.bottom)));
            if (item.plate.gradientStyle != 0)
            {
                plate.Set("gradientStyle", json::Value(item.plate.gradientStyle));
            }
            if (!item.plate.strokeColor.empty())
            {
                plate.Set("strokeColor",
                          json::Value(WideToUtf8(item.plate.strokeColor)));
            }
            if (item.plate.strokeOpacity >= 0.0f)
            {
                plate.Set("strokeOpacity",
                          json::Value(static_cast<double>(item.plate.strokeOpacity)));
            }
            entry.Set("plate", std::move(plate));
        }

        apps.PushBack(std::move(entry));
    }

    root.Set("apps", std::move(apps));

    json::Value pins(json::Value::Type::Array);
    for (const std::wstring& pin : config.launcherPins)
    {
        pins.PushBack(json::Value(WideToUtf8(pin)));
    }
    root.Set("launcherPins", std::move(pins));

    json::Value hidden(json::Value::Type::Array);
    for (const std::wstring& entry : config.launcherHidden)
    {
        hidden.PushBack(json::Value(WideToUtf8(entry)));
    }
    root.Set("launcherHidden", std::move(hidden));

    json::Value search(json::Value::Type::Object);
    search.Set("engine", config.search.engine);
    search.Set("apps", config.search.apps);
    search.Set("web", config.search.web);
    search.Set("suggestions", config.search.suggestions);
    json::Value types(json::Value::Type::Array), excluded(json::Value::Type::Array);
    for (bool enabled : config.search.types) types.PushBack(enabled);
    for (const auto& path : config.search.excluded) excluded.PushBack(WideToUtf8(path));
    search.Set("types", std::move(types));
    search.Set("excluded", std::move(excluded));
    root.Set("spotlight", std::move(search));

    const std::string text = json::Serialize(root, true);
    return WriteFileAtomically(FilePath(), text);
}

} // namespace ld
