// SPDX-FileCopyrightText: 2026 Reion Wong <reionwong@gmail.com>
// SPDX-License-Identifier: BSD-3-Clause

#include "ui/appearance.h"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstring>
#include <optional>
#include <string>
#include <systemd/sd-bus.h>

#include "base/dbus.h"
#include "ui/theme.h"

namespace cutefish::ui {

static constexpr const char* kService = "org.cutefish.Services";
static constexpr const char* kPath = "/org/cutefish/Services/Appearance";
static constexpr const char* kInterface = "org.cutefish.Services.Appearance";

// The accents, in the order of the setting's index.

static std::optional<Color> parseHexRgb(const std::string& hex)
{
    if (hex.size() != 7 || hex[0] != '#')
        return std::nullopt;
    uint32_t rgb = 0;
    for (size_t i = 1; i < 7; ++i) {
        const char c = hex[i];
        uint32_t nib = 0;
        if (c >= '0' && c <= '9')
            nib = uint32_t(c - '0');
        else if (c >= 'a' && c <= 'f')
            nib = uint32_t(10 + (c - 'a'));
        else if (c >= 'A' && c <= 'F')
            nib = uint32_t(10 + (c - 'A'));
        else
            return std::nullopt;
        rgb = (rgb << 4) | nib;
    }
    return Color::rgb(rgb);
}

static Color adjustHsl(Color base, double targetLight, double maxSat, bool forceLight = false)
{
    const double r = base.r / 255.0;
    const double g = base.g / 255.0;
    const double b = base.b / 255.0;
    const double maxC = std::max({r, g, b});
    const double minC = std::min({r, g, b});
    const double delta = maxC - minC;
    double l = (maxC + minC) * 0.5;
    double s = (delta < 1e-6) ? 0.0 : delta / (1.0 - std::fabs(2.0 * l - 1.0));
    double h = 0.0;
    if (delta >= 1e-6) {
        if (maxC == r)
            h = std::fmod((g - b) / delta, 6.0);
        else if (maxC == g)
            h = ((b - r) / delta) + 2.0;
        else
            h = ((r - g) / delta) + 4.0;
        h *= 60.0;
        if (h < 0.0)
            h += 360.0;
    }
    s = std::min(s, maxSat);
    l = forceLight ? targetLight : std::min(l, targetLight);
    const double c = (1.0 - std::fabs(2.0 * l - 1.0)) * s;
    const double x = c * (1.0 - std::fabs(std::fmod(h / 60.0, 2.0) - 1.0));
    const double m = l - c * 0.5;
    double nr = 0.0, ng = 0.0, nb = 0.0;
    if (h < 60.0) { nr = c; ng = x; }
    else if (h < 120.0) { nr = x; ng = c; }
    else if (h < 180.0) { ng = c; nb = x; }
    else if (h < 240.0) { ng = x; nb = c; }
    else if (h < 300.0) { nr = x; nb = c; }
    else { nr = c; nb = x; }
    const uint32_t rb = uint32_t(std::lround(std::clamp(nr + m, 0.0, 1.0) * 255.0));
    const uint32_t gb = uint32_t(std::lround(std::clamp(ng + m, 0.0, 1.0) * 255.0));
    const uint32_t bb = uint32_t(std::lround(std::clamp(nb + m, 0.0, 1.0) * 255.0));
    return Color::rgb((rb << 16) | (gb << 8) | bb);
}

static const Color kAccents[] = {
    accent::blue, accent::red, accent::green, accent::purple, accent::pink, accent::orange, accent::grey,
};

AppearanceWatcher::AppearanceWatcher(base::dbus::Connection& connection)
    : m_connection(connection)
{
    sd_bus* bus = connection.bus();
    sd_bus_match_signal_async(bus, &m_match, kService, kPath, kInterface, nullptr,
                              &AppearanceWatcher::changed, nullptr, this);
    sd_bus_call_method_async(bus, &m_call, kService, kPath, "org.freedesktop.DBus.Properties", "GetAll",
                             &AppearanceWatcher::replied, this, "s", kInterface);
}

void AppearanceWatcher::advance()
{
    while (sd_bus_process(m_connection.bus(), nullptr) > 0) {
    }
}

void AppearanceWatcher::waitForSettings()
{
    sd_bus* bus = m_connection.bus();
    while (m_call) {
        const int r = sd_bus_process(bus, nullptr);
        if (r < 0)
            break;
        if (r == 0 && sd_bus_wait(bus, UINT64_MAX) < 0)
            break;
    }
    m_waited = true;
    if (m_firstReply) {
        apply(m_firstReply);
        m_firstReply = sd_bus_message_unref(m_firstReply);
    }
}

AppearanceWatcher::~AppearanceWatcher()
{
    sd_bus_message_unref(m_firstReply);
    sd_bus_slot_unref(m_call);
    sd_bus_slot_unref(m_match);
}

int AppearanceWatcher::changed(sd_bus_message* message, void* data, sd_bus_error*)
{
    auto* self = static_cast<AppearanceWatcher*>(data);
    const char* member = sd_bus_message_get_member(message);
    // Wallpaper and cursor signals change nothing the toolkit draws.
    if (!member || (std::strstr(member, "allpaper") && std::strcmp(member, "autoAccentFromWallpaperChanged") != 0)
        || std::strstr(member, "ursor") || std::strstr(member, "ackground"))
        return 0;
    sd_bus_slot_unref(self->m_call);
    self->m_call = nullptr;
    sd_bus_call_method_async(self->m_connection.bus(), &self->m_call, kService, kPath,
                             "org.freedesktop.DBus.Properties", "GetAll",
                             &AppearanceWatcher::replied, self, "s", kInterface);
    return 0;
}

int AppearanceWatcher::replied(sd_bus_message* reply, void* data, sd_bus_error*)
{
    auto* self = static_cast<AppearanceWatcher*>(data);
    if (!sd_bus_message_is_method_error(reply, nullptr)) {
        if (self->m_waited) {
            apply(reply);
        } else {
            sd_bus_message_unref(self->m_firstReply);
            self->m_firstReply = sd_bus_message_ref(reply);
        }
    }
    sd_bus_slot_unref(self->m_call);
    self->m_call = nullptr;
    return 0;
}

void AppearanceWatcher::apply(sd_bus_message* reply)
{
    bool dark = Theme::current().darkMode;
    int accent = 0;
    double pointSize = Theme::current().fontPointSize;
    std::string family = Theme::current().fontFamily;
    std::string fixedFamily = Theme::current().fixedFontFamily;
    std::string iconTheme = Theme::current().iconTheme;
    bool continuous = Theme::current().continuousCorners;
    bool coloredControls = Theme::current().coloredWindowControls;
    bool tintedIcons = Theme::current().tintedIcons;
    bool autoAccent = false;
    std::string customAccent;

    if (sd_bus_message_enter_container(reply, 'a', "{sv}") < 0)
        return;
    while (sd_bus_message_enter_container(reply, 'e', "sv") > 0) {
        const char* name = nullptr;
        sd_bus_message_read(reply, "s", &name);
        const std::string key = name ? name : "";
        const char* contents = nullptr;
        sd_bus_message_peek_type(reply, nullptr, &contents);
        if (sd_bus_message_enter_container(reply, 'v', contents) < 0)
            break;
        const std::string type = contents ? contents : "";
        if (type == "b") {
            int value = 0;
            sd_bus_message_read(reply, "b", &value);
            if (key == "isDarkMode")
                dark = value;
            else if (key == "continuousCorners")
                continuous = value;
            else if (key == "coloredWindowControls")
                coloredControls = value;
            else if (key == "tintedIcons")
                tintedIcons = value;
            else if (key == "autoAccentFromWallpaper")
                autoAccent = value;
        } else if (type == "i") {
            int value = 0;
            sd_bus_message_read(reply, "i", &value);
            if (key == "accentColor")
                accent = value;
        } else if (type == "d") {
            double value = 0;
            sd_bus_message_read(reply, "d", &value);
            if (key == "systemFontPointSize" && value > 0)
                pointSize = value;
        } else if (type == "s") {
            const char* value = nullptr;
            sd_bus_message_read(reply, "s", &value);
            if (key == "systemFont" && value)
                family = value;
            else if (key == "systemFixedFont" && value)
                fixedFamily = value;
            else if (key == "iconTheme" && value && *value)
                iconTheme = value;
            else if (key == "customAccentColor" && value)
                customAccent = value;
        } else {
            sd_bus_message_skip(reply, contents);
        }
        sd_bus_message_exit_container(reply);
        sd_bus_message_exit_container(reply);
    }
    sd_bus_message_exit_container(reply);

    Theme theme = dark ? Theme::dark() : Theme::light();
    const size_t colon = customAccent.find(':');
    const std::string rawHex = (colon != std::string::npos) ? customAccent.substr(colon + 1) : customAccent;
    const double uiLightCap = dark ? 0.68 : 0.44;
    if (const auto custom = parseHexRgb(rawHex)) {
        theme.highlight = adjustHsl(*custom, uiLightCap, 0.48, autoAccent);
        theme.iconTint = autoAccent ? adjustHsl(*custom, 0.84, 0.46, true) : *custom;
    } else if (accent >= 0 && accent < int(std::size(kAccents))) {
        theme.highlight = kAccents[accent];
    }
    theme.fontPointSize = pointSize;
    theme.fontFamily = family;
    theme.fixedFontFamily = fixedFamily;
    theme.iconTheme = iconTheme;
    theme.continuousCorners = continuous;
    theme.coloredWindowControls = coloredControls;
    theme.tintedIcons = tintedIcons;
    Theme::setCurrent(theme);
}

} // namespace cutefish::ui
