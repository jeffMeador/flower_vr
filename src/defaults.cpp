#include "defaults.h"
#include "log.h"
#include "game.h"
#include <Windows.h>
#include <string>
#include <cstdio>
#include <cstring>

// Same values as vrmod.ini.example, except the square size, which matches the
// auto-created vrmod_Flower.cfg below.
static const char kDefaultIni[] =
    "[stereo]\r\n"
    "render=double\r\n"
    "enabled=1\r\n"
    "separation=0.0650\r\n"
    "shiftEyePosition=0\r\n"
    "lens=off\r\n"
    "worldScale=0.3000\r\n"
    "motionBlur=1\r\n"
    "depthOfField=1\r\n"
    "dofNear=1\r\n"
    "dofFar=0\r\n"
    "\r\n"
    "[debug]\r\n"
    "fakepad=0\r\n"
    "\r\n"
    "[xr]\r\n"
    "depth=0\r\n"
    "headCamera=1\r\n"
    "cameraBack=1.50\r\n"
    "cameraUp=0.55\r\n"
    "cameraSide=-0.25\r\n"
    "cameraFlights=1\r\n"
    "maxSquare=2160\r\n"
    "steering=motion\r\n"
    "pitchRestDegrees=10\r\n"
    "decouplePitch=1\r\n";


static bool Exists(const std::wstring& p) { return GetFileAttributesW(p.c_str()) != INVALID_FILE_ATTRIBUTES; }

static bool ReadAll(const std::wstring& p, std::string& out)
{
    FILE* f = nullptr;
    if (_wfopen_s(&f, p.c_str(), L"rb") != 0 || !f) return false;
    char buf[8192];
    size_t n;
    while ((n = fread(buf, 1, sizeof(buf), f)) > 0) out.append(buf, n);
    fclose(f);
    return true;
}

static bool WriteAll(const std::wstring& p, const std::string& data)
{
    FILE* f = nullptr;
    if (_wfopen_s(&f, p.c_str(), L"wb") != 0 || !f) return false;
    bool ok = fwrite(data.data(), 1, data.size(), f) == data.size();
    fclose(f);
    return ok;
}

void EnsureDefaultSettings(const wchar_t* dllDir)
{
    std::wstring dir(dllDir);

    std::wstring ini = dir + L"\\vrmod.ini";
    if (!Exists(ini))
    {
        std::string text = kDefaultIni;
        if (!wcscmp(Game().name, L"Journey"))
        {
            // Flower's viewpoint offset (behind/above its chase camera) put the eyes
            // where Journey doesn't draw the ground: gaps and popping around you.
            const char* from[3] = { "cameraBack=1.50", "cameraUp=0.55", "cameraSide=-0.25" };
            const char* to[3] = { "cameraBack=0", "cameraUp=0", "cameraSide=0" };
            for (int i = 0; i < 3; ++i) { size_t at = text.find(from[i]); if (at != std::string::npos) text.replace(at, strlen(from[i]), to[i]); }
        }
        bool ok = WriteAll(ini, text);
        Log("[defaults] no vrmod.ini: %s one with the recommended settings", ok ? "wrote" : "could NOT write");
    }

    const GameInfo& game = Game();
    std::wstring cfg = dir + L"\\" + game.vrSettingsName;
    UINT side = GetPrivateProfileIntW(L"xr", L"maxSquare", 2160, ini.c_str());
    if (!side) side = 2160;
    char screen[200];
    sprintf_s(screen, "<Screen Anisotrophy=\"16\" FullScreen=\"false\" Height=\"%u\" MultiSampleCount=\"4\" VSync=\"true\" Width=\"%u\"/>", side, side);
    if (Exists(cfg))
    {
        // An existing VR settings file whose window isn't the square, windowed
        // size (the game wrote its own defaults - native fullscreen - because
        // there was no normal settings file to copy on the first run, or it was
        // edited): the stereo, head tracking and menus all assume a square
        // frame. Fix just its <Screen> line.
        std::string text;
        if (!ReadAll(cfg, text)) return;
        size_t a = text.find("<Screen ");
        size_t b = a == std::string::npos ? a : text.find("/>", a);
        if (b == std::string::npos) return;
        const std::string cur = text.substr(a, b + 2 - a);
        auto attr = [&](const char* name) -> unsigned {
            size_t at = cur.find(std::string(name) + "=\"");
            return at == std::string::npos ? 0u : (unsigned)strtoul(cur.c_str() + at + strlen(name) + 2, nullptr, 10);
        };
        const unsigned w = attr("Width"), h = attr("Height");
        const bool full = cur.find("FullScreen=\"true\"") != std::string::npos;
        if (w == h && w > 0 && !full) return; // any square windowed size is a choice (e.g. smaller for a weaker GPU)
        // Keep its other choices (MSAA, anisotropy); square, windowed.
        std::string fixed = cur;
        auto setAttr = [&](const char* name, const std::string& v) {
            size_t at = fixed.find(std::string(name) + "=\"");
            if (at == std::string::npos) return;
            size_t vs = at + strlen(name) + 2, ve = fixed.find('"', vs);
            if (ve != std::string::npos) fixed.replace(vs, ve - vs, v);
        };
        setAttr("Width", std::to_string(side));
        setAttr("Height", std::to_string(side));
        setAttr("FullScreen", "false");
        text.replace(a, b + 2 - a, fixed);
        const bool ok = WriteAll(cfg, text);
        Log("[defaults] %ls had a %ux%u%s screen: %s it to a windowed %u x %u square",
            game.vrSettingsName.c_str(), w, h, full ? " fullscreen" : "", ok ? "set" : "could NOT set", side, side);
        return;
    }
    const std::wstring& src = game.settingsPath;
    std::string text;
    if (src.empty() || !ReadAll(src, text))
    {
        Log("[defaults] no %ls and no %ls to base it on: the game makes its own this time; "
            "restart the game once and the mod sets it to the square VR window",
            game.vrSettingsName.c_str(), src.c_str());
        return;
    }
    size_t a = text.find("<Screen ");
    size_t b = a == std::string::npos ? a : text.find("/>", a);
    if (b == std::string::npos)
    {
        Log("[defaults] %ls has no <Screen> setting; %ls not created", src.c_str(), game.vrSettingsName.c_str());
        return;
    }
    // Square size = the ini's maxSquare, so the mode list offers exactly this size.
    text.replace(a, b + 2 - a, screen);
    bool ok = WriteAll(cfg, text);
    Log("[defaults] no %ls: %s one from %ls with a square %u x %u, 4x MSAA, windowed screen",
        game.vrSettingsName.c_str(), ok ? "made" : "could NOT make", src.c_str(), side, side);
}
