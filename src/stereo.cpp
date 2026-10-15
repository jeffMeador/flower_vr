#include "stereo.h"
#include "log.h"
#include "keys.h"
#include "game.h"
#include <cstdlib>

static StereoConfig g_cfg;
static int   g_eye = -1;
static uint64_t g_frame = 0;
static uint64_t g_key = 1;
static wchar_t g_iniPath[MAX_PATH] = {};

// Game projection, recovered from the camera's ViewProj.
static bool  g_projKnown = false;
static uint64_t g_projFrame = 0; // frame the camera was last observed
static float g_xs = 0, g_ys = 0, g_A = 0, g_B = 0;
static float g_right[3] = {}, g_up[3] = {}, g_fwd[3] = {}; // canonical axes in world space
static Mat4 g_lastVP{};                                      // the game camera's view-projection, as observed

struct EyePose { bool set = false; float rot[9]; float pos[3]; };
struct DisplayFov { bool set = false; float tanL, tanR, tanU, tanD, cropX, cropY; };
static EyePose g_pendingPose[2], g_activePoses[2];
static int g_renderEye = 0; // which eye draws are being patched for (0 left, 1 right)
static DisplayFov g_display[2];

// Cached K = P_new * T * P_game^-1 for the current key.
static uint64_t g_kKey[2] = {};
static Mat4 g_K[2];
static float g_viewShiftX[2] = {}; // canonical x translation of T (for modelView)
static float g_eyeWorld[2][3] = {};
static float g_tRot[2][9] = {};     // T's rotation: game canonical -> eye canonical (row-major)
static float g_eyeCanonPos[2][3] = {}; // eye position in the rendered camera's canonical axes
static float g_pnXY[2][4] = {};     // eye projection: sx, ox, sy, oy (ndc = s * q / qz + o)

StereoConfig& Stereo() { return g_cfg; }

static float ReadIniFloat(const wchar_t* key, float def)
{
    wchar_t buf[64], defStr[64];
    swprintf_s(defStr, L"%g", def);
    GetPrivateProfileStringW(L"stereo", key, defStr, buf, 64, g_iniPath);
    return (float)_wtof(buf);
}

void StereoLoadConfig(const wchar_t* dllDir)
{
    swprintf_s(g_iniPath, L"%s\\vrmod.ini", dllDir);
    g_cfg.enabled = ReadIniFloat(L"enabled", 1.0f) != 0.0f;
    g_cfg.separation = ReadIniFloat(L"separation", g_cfg.separation);
    g_cfg.worldScale = ReadIniFloat(L"worldScale", g_cfg.worldScale);
    if (g_cfg.worldScale < 0.1f) g_cfg.worldScale = 0.1f;
    if (g_cfg.worldScale > 10.0f) g_cfg.worldScale = 10.0f;
    g_cfg.shiftEyePosition = ReadIniFloat(L"shiftEyePosition", 0.0f) != 0.0f;
    wchar_t mode[32];
    GetPrivateProfileStringW(L"stereo", L"render", L"alternate", mode, 32, g_iniPath);
    g_cfg.doubleRender = _wcsicmp(mode, L"double") == 0;
    g_cfg.motionBlur = ReadIniFloat(L"motionBlur", 0.0f) != 0.0f;
    // Journey: every head movement counts as camera motion for its motion blur,
    // which smeared the whole view in VR (A/B with a turning test head). Off
    // unless [stereo] journeyMotionBlur=1.
    if (!wcscmp(Game().name, L"Journey")) g_cfg.motionBlur = ReadIniFloat(L"journeyMotionBlur", 0.0f) != 0.0f;
    g_cfg.depthOfField = ReadIniFloat(L"depthOfField", 0.0f) != 0.0f;
    g_cfg.sparkleSize = ReadIniFloat(L"sparkleSize", 0.5f);
    g_cfg.dofNear = ReadIniFloat(L"dofNear", 1.0f);
    g_cfg.dofFar = ReadIniFloat(L"dofFar", 1.0f);
    wchar_t lens[32];
    GetPrivateProfileStringW(L"stereo", L"lens", L"game", lens, 32, g_iniPath);
    g_cfg.lensMode = _wcsicmp(lens, L"fixed") == 0 ? 1 : _wcsicmp(lens, L"off") == 0 ? 2 : 0;
    Log("[stereo] config: motionBlur=%d depthOfField=%d (near blur x%.2f, far blur x%.2f) sparkleSize=%.2f", g_cfg.motionBlur,
        g_cfg.depthOfField, g_cfg.dofNear, g_cfg.dofFar, g_cfg.sparkleSize);
    Log("[stereo] config: enabled=%d render=%s separation=%.4f worldScale=%.3f shiftEyePosition=%d lens=%d",
        g_cfg.enabled, g_cfg.doubleRender ? "double" : "alternate", g_cfg.separation, g_cfg.worldScale,
        g_cfg.shiftEyePosition, g_cfg.lensMode);
}

static void SaveIni(const wchar_t* key, const wchar_t* value)
{
    WritePrivateProfileStringW(L"stereo", key, value, g_iniPath);
}

static void SaveScale()
{
    // Keep world scale sane: it once collapsed to 0.0012 (flat image, no
    // head-movement parallax) when each key press fired several times.
    if (g_cfg.worldScale < 0.1f) g_cfg.worldScale = 0.1f;
    if (g_cfg.worldScale > 10.0f) g_cfg.worldScale = 10.0f;
    if (g_cfg.separation < 0.0065f) g_cfg.separation = 0.0065f;
    if (g_cfg.separation > 0.65f) g_cfg.separation = 0.65f;
    wchar_t v[32];
    swprintf_s(v, L"%.4f", g_cfg.worldScale); SaveIni(L"worldScale", v);
    swprintf_s(v, L"%.4f", g_cfg.separation); SaveIni(L"separation", v);
}

static bool KeyPressed(int vk)
{
    return KeyEdge(vk);
}

static int EyeIndex()
{
    return (g_eye > 0 && g_cfg.enabled) ? 1 : 0;
}

void StereoFrameBoundary()
{
    ++g_frame;
    ++g_key;
    g_eye = -g_eye;
    static bool wasFresh = false;
    bool fresh = g_projKnown && g_frame - g_projFrame < 10;
    if (fresh != wasFresh)
    {
        wasFresh = fresh;
        Log("[stereo] frame %llu: %s", (unsigned long long)g_frame, fresh ? "3D camera live -> full VR" : "no 3D camera -> virtual screen");
    }
    g_activePoses[0] = g_pendingPose[0];
    g_activePoses[1] = g_pendingPose[1];
    if (!g_cfg.doubleRender) g_renderEye = EyeIndex();

    if (KeyPressed(VK_F9))
    {
        g_cfg.enabled = !g_cfg.enabled;
        Log("[stereo] F9: enabled=%d", g_cfg.enabled);
    }
    if (KeyPressed(VK_F10))
    {
        g_cfg.separation /= 1.25f;
        g_cfg.worldScale /= 1.25f;
        Log("[stereo] F10: separation=%.4f worldScale=%.3f", g_cfg.separation, g_cfg.worldScale);
        SaveScale();
    }
    if (KeyPressed(VK_F11))
    {
        g_cfg.separation *= 1.25f;
        g_cfg.worldScale *= 1.25f;
        Log("[stereo] F11: separation=%.4f worldScale=%.3f", g_cfg.separation, g_cfg.worldScale);
        SaveScale();
    }
    if (KeyPressed(VK_F2))
    {
        static const wchar_t* names[3] = { L"game", L"fixed", L"off" };
        g_cfg.lensMode = (g_cfg.lensMode + 1) % 3;
        g_cfg.lensLockPending = g_cfg.lensMode == 1;
        SaveIni(L"lens", names[g_cfg.lensMode]);
        Log("[stereo] F2: lens mode %ls", names[g_cfg.lensMode]);
    }
    if (KeyPressed(VK_F1))
    {
        g_cfg.depthOfField = !g_cfg.depthOfField;
        SaveIni(L"depthOfField", g_cfg.depthOfField ? L"1" : L"0");
        Log("[stereo] F1: depth of field %s", g_cfg.depthOfField ? "on" : "off");
    }
    if (KeyPressed(VK_F5))
    {
        g_cfg.motionBlur = !g_cfg.motionBlur;
        SaveIni(L"motionBlur", g_cfg.motionBlur ? L"1" : L"0");
        Log("[stereo] F5: motion trails (motion blur + glare history) %s", g_cfg.motionBlur ? "on" : "off");
    }
    if (KeyPressed(VK_F8))
    {
        g_cfg.shiftEyePosition = !g_cfg.shiftEyePosition;
        Log("[stereo] F8: shiftEyePosition=%d", g_cfg.shiftEyePosition);
    }
}

void StereoSetRenderEye(int eyeIndex)
{
    g_renderEye = eyeIndex ? 1 : 0;
}

int StereoCurrentEye()
{
    return (g_cfg.enabled && g_projKnown) ? g_eye : 0;
}

static float Len3(float a, float b, float c) { return sqrtf(a * a + b * b + c * c); }

void StereoObserveViewProj(const Mat4& vp)
{
    // VP = P * V with V rigid: row 0 = xs * right, row 1 = ys * up,
    // row 3 = forward (unit), row 2 = A * forward + (0,0,0,B).
    float c0 = Len3(vp.m[0][0], vp.m[0][1], vp.m[0][2]);
    float c1 = Len3(vp.m[1][0], vp.m[1][1], vp.m[1][2]);
    float c3 = Len3(vp.m[3][0], vp.m[3][1], vp.m[3][2]);
    if (c0 < 1e-4f || c1 < 1e-4f || c3 < 1e-4f)
        return; // not a perspective camera (UI/ortho)

    float A = (vp.m[2][0] * vp.m[3][0] + vp.m[2][1] * vp.m[3][1] + vp.m[2][2] * vp.m[3][2]) / (c3 * c3);
    float B = vp.m[2][3] - A * vp.m[3][3];
    if (fabsf(B) < 1e-9f) return;

    if (c0 != g_xs || c1 != g_ys || A != g_A || B != g_B) ++g_key;
    g_xs = c0; g_ys = c1; g_A = A; g_B = B;
    g_lastVP = vp;
    for (int i = 0; i < 3; ++i)
    {
        g_right[i] = vp.m[0][i] / c0;
        g_up[i] = vp.m[1][i] / c1;
        g_fwd[i] = vp.m[3][i] / c3;
    }

    if (!g_projKnown || (g_frame % 600) == 0)
        Log("[stereo] proj from VP: xs=%.4f ys=%.4f |wrow|=%.4f A=%.5f B=%.5f right=(%.3f %.3f %.3f) up=(%.3f %.3f %.3f)",
            c0, c1, c3, A, B, g_right[0], g_right[1], g_right[2], g_up[0], g_up[1], g_up[2]);
    g_projKnown = true;
    g_projFrame = g_frame;
}

bool StereoProjectionFresh()
{
    // A 3D camera was seen in the last few frames (false in menus/videos).
    return g_projKnown && g_frame - g_projFrame < 10;
}

bool StereoDepthRange(float& nearUnits, float& farUnits)
{
    // Game projection depth row: z_ndc = A + B/d (D3D, 0 = near, 1 = far).
    if (!g_projKnown || fabsf(g_A) < 1e-6f || fabsf(1.0f - g_A) < 1e-9f) return false;
    nearUnits = -g_B / g_A;
    farUnits = g_B / (1.0f - g_A);
    return nearUnits > 0 && farUnits > nearUnits;
}

bool StereoProjection(float& xs, float& ys)
{
    xs = g_xs; ys = g_ys;
    return g_projKnown;
}

void StereoSetEyePose(int eyeIndex, const float rot[9], const float pos[3])
{
    EyePose& p = g_pendingPose[eyeIndex];
    p.set = true;
    memcpy(p.rot, rot, sizeof(p.rot));
    memcpy(p.pos, pos, sizeof(p.pos));
}

// Head pose: written by the XR code (render thread), consumed by the engine's
// camera update (possibly another thread).
static SRWLOCK g_headLock = SRWLOCK_INIT;
static EyePose g_pendingHead;   // latest prediction
static EyePose g_appliedHead;   // what the engine camera was actually turned by

void StereoSetHeadPose(const float rot[9], const float pos[3])
{
    AcquireSRWLockExclusive(&g_headLock);
    g_pendingHead.set = true;
    memcpy(g_pendingHead.rot, rot, sizeof(g_pendingHead.rot));
    memcpy(g_pendingHead.pos, pos, sizeof(g_pendingHead.pos));
    ReleaseSRWLockExclusive(&g_headLock);
}

void StereoHeadNotApplied()
{
    AcquireSRWLockExclusive(&g_headLock);
    if (g_appliedHead.set) { g_appliedHead.set = false; ++g_key; }
    ReleaseSRWLockExclusive(&g_headLock);
}

bool StereoTakeHeadForCamera(const float* cam, float rot[9], float pos[3])
{
    AcquireSRWLockExclusive(&g_headLock);
    EyePose h = g_pendingHead;
    g_appliedHead = h;
    ++g_key;
    ReleaseSRWLockExclusive(&g_headLock);
    if (!h.set) return false;

    // The engine camera's axes vs. what the draws show: expect x = screen
    // right, y = screen up, and z = either back (OpenXR-like) or forward.
    float dx = cam[0] * g_right[0] + cam[1] * g_right[1] + cam[2] * g_right[2];
    float dy = cam[4] * g_up[0] + cam[5] * g_up[1] + cam[6] * g_up[2];
    float dz = cam[8] * g_fwd[0] + cam[9] * g_fwd[1] + cam[10] * g_fwd[2];
    static int logged = 0;
    if (logged++ < 3)
        Log("[stereo] engine camera axes vs screen: x.right=%.3f y.up=%.3f z.fwd=%.3f", dx, dy, dz);

    // OpenXR pose is x right / y up / z back. If the engine camera's z points
    // forward, flip z (conjugate by diag(1,1,-1)). Decide this ONCE: the
    // screen axes come from the previous frame, which already includes the
    // head turn, so beyond +/-90 deg of yaw the dot product changes sign and
    // re-deciding every frame mirrored horizontal tracking.
    static int zSign = 0;
    if (zSign == 0 && fabsf(dz) > 0.9f)
    {
        zSign = dz > 0 ? -1 : 1;
        Log("[stereo] engine camera z axis points %s; locked", zSign < 0 ? "forward (flipping)" : "back (OpenXR-like)");
    }
    if (zSign == 0)
    {
        StereoHeadNotApplied(); // not decided yet: leave the camera alone this frame
        return false;
    }
    const float s[3] = { 1, 1, (float)zSign };
    for (int i = 0; i < 3; ++i)
    {
        for (int j = 0; j < 3; ++j) rot[i * 3 + j] = s[i] * h.rot[i * 3 + j] * s[j];
        pos[i] = s[i] * h.pos[i] * g_cfg.worldScale;
    }
    return true;
}

void StereoSetDisplayFov(int eyeIndex, float tanL, float tanR, float tanU, float tanD, float cropFracX, float cropFracY)
{
    DisplayFov& d = g_display[eyeIndex];
    if (d.set && d.tanL == tanL && d.tanR == tanR && d.tanU == tanU && d.tanD == tanD && d.cropX == cropFracX && d.cropY == cropFracY)
        return;
    if (!d.set)
        Log("[stereo] display FOV eye %d: tan L=%.3f R=%.3f U=%.3f D=%.3f, crop %.3f x %.3f",
            eyeIndex, tanL, tanR, tanU, tanD, cropFracX, cropFracY);
    d = { true, tanL, tanR, tanU, tanD, cropFracX, cropFracY };
    ++g_key;
}

static const DisplayFov* CurrentDisplay()
{
    const DisplayFov& d = g_display[g_renderEye];
    return d.set ? &d : nullptr;
}

static bool g_mono = false; // cinema mode: draw the game's own flat view in both eyes
void StereoSetMono(bool mono) { g_mono = mono; }

uint64_t StereoPatchKey()
{
    if (g_mono) return 0;
    // Only while a 3D camera is live: menus/videos after a level must not be remapped with a stale camera.
    if (!g_projKnown || g_frame - g_projFrame >= 10) return 0;
    if (!(StereoCurrentEye() != 0 || g_cfg.doubleRender || CurrentDisplay() || g_activePoses[g_renderEye].set)) return 0;
    return (g_key << 1) | (uint64_t)g_renderEye; // distinct per eye
}

static Mat4 Identity()
{
    Mat4 m{};
    for (int i = 0; i < 4; ++i) m.m[i][i] = 1.0f;
    return m;
}

static void BuildK()
{
    // P_game^-1: canonical (x, y, d, 1) from clip (cx, cy, cz, cw).
    Mat4 pinv{};
    pinv.m[0][0] = 1.0f / g_xs;
    pinv.m[1][1] = 1.0f / g_ys;
    pinv.m[2][3] = 1.0f;
    pinv.m[3][2] = 1.0f / g_B;
    pinv.m[3][3] = -g_A / g_B;

    // T: world (game camera) canonical space -> eye canonical space.
    Mat4 t = Identity();
    float eyeCanon[3] = {};
    if (g_activePoses[g_renderEye].set)
    {
        // OpenXR poses (R, p) in x right / y up / z back; canonical flips z.
        // The rendered camera already includes the applied head pose H, so
        // the eye view relative to it is inverse(E) * H = [Re^T Rh | Re^T (ph - pe)].
        // T = S * that * S, S = diag(1, 1, -1).
        AcquireSRWLockShared(&g_headLock);
        EyePose h = g_appliedHead;
        ReleaseSRWLockShared(&g_headLock);
        static const float I3[9] = { 1, 0, 0, 0, 1, 0, 0, 0, 1 };
        const float* Rh = h.set ? h.rot : I3;
        float ph[3] = {};
        if (h.set) for (int i = 0; i < 3; ++i) ph[i] = h.pos[i] * g_cfg.worldScale;

        const float* Re = g_activePoses[g_renderEye].rot;
        float pe[3] = { g_activePoses[g_renderEye].pos[0] * g_cfg.worldScale, g_activePoses[g_renderEye].pos[1] * g_cfg.worldScale, g_activePoses[g_renderEye].pos[2] * g_cfg.worldScale };
        const float s[3] = { 1, 1, -1 };
        for (int i = 0; i < 3; ++i)
        {
            for (int j = 0; j < 3; ++j)
            {
                float v = 0;
                for (int k = 0; k < 3; ++k) v += Re[k * 3 + i] * Rh[k * 3 + j]; // (Re^T Rh)[i][j]
                t.m[i][j] = s[i] * v * s[j];
            }
            float v = 0;
            for (int k = 0; k < 3; ++k) v += Re[k * 3 + i] * (ph[k] - pe[k]);
            t.m[i][3] = s[i] * v;
        }
        // Eye position relative to the rendered camera, in its canonical axes.
        for (int i = 0; i < 3; ++i)
        {
            float v = 0;
            for (int k = 0; k < 3; ++k) v += Rh[k * 3 + i] * (pe[k] - ph[k]);
            eyeCanon[i] = s[i] * v;
        }
    }
    else
    {
        int sign = g_cfg.doubleRender ? (g_renderEye ? 1 : -1) : StereoCurrentEye();
        float e = sign * 0.5f * g_cfg.separation;
        t.m[0][3] = -e;
        eyeCanon[0] = e;
    }
    g_viewShiftX[g_renderEye] = t.m[0][3];
    for (int i = 0; i < 3; ++i) { for (int j = 0; j < 3; ++j) g_tRot[g_renderEye][i * 3 + j] = t.m[i][j]; g_eyeCanonPos[g_renderEye][i] = eyeCanon[i]; }
    for (int i = 0; i < 3; ++i)
        g_eyeWorld[g_renderEye][i] = eyeCanon[0] * g_right[i] + eyeCanon[1] * g_up[i] + eyeCanon[2] * g_fwd[i];

    // P_new: headset eye FOV into the crop, or the game's own projection.
    Mat4 pn{};
    const DisplayFov* d = CurrentDisplay();
    if (d)
    {
        pn.m[0][0] = d->cropX * 2.0f / (d->tanR - d->tanL);
        pn.m[0][2] = -d->cropX * (d->tanR + d->tanL) / (d->tanR - d->tanL);
        pn.m[1][1] = d->cropY * 2.0f / (d->tanU - d->tanD);
        pn.m[1][2] = -d->cropY * (d->tanU + d->tanD) / (d->tanU - d->tanD);
    }
    else
    {
        pn.m[0][0] = g_xs;
        pn.m[1][1] = g_ys;
    }
    pn.m[2][2] = g_A;
    pn.m[2][3] = g_B;
    pn.m[3][2] = 1.0f;

    g_pnXY[g_renderEye][0] = pn.m[0][0]; g_pnXY[g_renderEye][1] = pn.m[0][2];
    g_pnXY[g_renderEye][2] = pn.m[1][1]; g_pnXY[g_renderEye][3] = pn.m[1][2];
    g_K[g_renderEye] = Mat4Mul(Mat4Mul(pn, t), pinv);
    g_kKey[g_renderEye] = g_key;
    if ((g_frame % 450) == 0)
    {
        // eye forward in reference space is -R[:,2]; yaw 0 = straight ahead, + = left
        const float* R = g_activePoses[g_renderEye].rot;
        Log("[stereo] K eye=%d pose=%d yaw=%.1f pitch=%.1f pos=(%.3f %.3f %.3f) T0=(%.3f %.3f %.3f %.3f)", g_eye, g_activePoses[g_renderEye].set,
            g_activePoses[g_renderEye].set ? atan2f(R[2], R[8]) * 57.2958f : 0.0f, g_activePoses[g_renderEye].set ? asinf(-R[5]) * 57.2958f : 0.0f,
            g_activePoses[g_renderEye].pos[0], g_activePoses[g_renderEye].pos[1], g_activePoses[g_renderEye].pos[2], t.m[0][0], t.m[0][1], t.m[0][2], t.m[0][3]);
    }
}

float StereoOverlayNdcShift(int eye, float meters)
{
    // Crossed disparity of a point `meters` ahead, as a sideways NDC shift for
    // this eye (+ left eye, - right eye); 0 without headset data.
    const EyePose& a = g_activePoses[0];
    const EyePose& b = g_activePoses[1];
    const DisplayFov& d = g_display[eye ? 1 : 0];
    if (!a.set || !b.set || !d.set || meters <= 0.01f) return 0.0f;
    const float dx = a.pos[0] - b.pos[0], dy = a.pos[1] - b.pos[1], dz = a.pos[2] - b.pos[2];
    const float k = (0.5f * sqrtf(dx * dx + dy * dy + dz * dz) / meters) * d.cropX * 2.0f / (d.tanR - d.tanL);
    return eye ? -k : k;
}

void StereoPatchClip(float* m)
{
    if (g_kKey[g_renderEye] != g_key) BuildK();
    Mat4 in;
    memcpy(&in, m, 64);
    Mat4 out = Mat4Mul(g_K[g_renderEye], in);
    memcpy(m, &out, 64);
}

bool StereoHasEyePoses()
{
    return g_activePoses[0].set && g_activePoses[1].set && g_display[0].set && g_display[1].set;
}

bool StereoProjectRefPoint(int eye, const float p[3], float* ox, float* oy)
{
    eye = eye ? 1 : 0;
    const EyePose& e = g_activePoses[eye];
    const DisplayFov& d = g_display[eye];
    if (!e.set || !d.set) return false;
    // Into the eye's frame (OpenXR: x right, y up, z back): d_e = R^T (p - pos).
    float v[3] = { p[0] - e.pos[0], p[1] - e.pos[1], p[2] - e.pos[2] }, q[3];
    for (int i = 0; i < 3; ++i) q[i] = e.rot[0 * 3 + i] * v[0] + e.rot[1 * 3 + i] * v[1] + e.rot[2 * 3 + i] * v[2];
    if (q[2] > -0.01f) return false; // behind the eye
    float tx = q[0] / -q[2], ty = q[1] / -q[2];
    *ox = d.cropX * (2.0f * tx - (d.tanR + d.tanL)) / (d.tanR - d.tanL);
    *oy = d.cropY * (2.0f * ty - (d.tanU + d.tanD)) / (d.tanU - d.tanD);
    return true;
}

bool StereoRefPointToClip(int eye, const float p[3], float clip[4])
{
    eye = eye ? 1 : 0;
    const EyePose& e = g_activePoses[eye];
    const DisplayFov& d = g_display[eye];
    if (!e.set || !d.set) return false;
    float v[3] = { p[0] - e.pos[0], p[1] - e.pos[1], p[2] - e.pos[2] }, q[3];
    for (int i = 0; i < 3; ++i) q[i] = e.rot[0 * 3 + i] * v[0] + e.rot[1 * 3 + i] * v[1] + e.rot[2 * 3 + i] * v[2];
    const float zc = -q[2]; // distance ahead of the eye (may be <= 0: the GPU clips it)
    const float sx = d.cropX * 2.0f / (d.tanR - d.tanL), ox = -d.cropX * (d.tanR + d.tanL) / (d.tanR - d.tanL);
    const float sy = d.cropY * 2.0f / (d.tanU - d.tanD), oy = -d.cropY * (d.tanU + d.tanD) / (d.tanU - d.tanD);
    clip[0] = sx * q[0] + ox * zc;
    clip[1] = sy * q[1] + oy * zc;
    clip[2] = 0.01f * zc; // just past the near plane: in front of everything, clipped behind the eye
    clip[3] = zc;
    return true;
}

bool StereoMapNdc(int eye, float x, float y, float* ox, float* oy)
{
    if (StereoPatchKey() == 0) return false;
    eye = eye ? 1 : 0;
    if (g_kKey[eye] != g_key)
    {
        int saved = g_renderEye;
        g_renderEye = eye;
        BuildK();
        g_renderEye = saved;
    }
    // A far point (NDC depth ~1) on the game's screen at (x, y): c' = K c.
    const float c[4] = { x, y, 0.999f, 1.0f };
    float o[4] = {};
    for (int i = 0; i < 4; ++i)
        for (int k = 0; k < 4; ++k) o[i] += g_K[eye].m[i][k] * c[k];
    if (o[3] <= 1e-6f) return false;
    *ox = o[0] / o[3];
    *oy = o[1] / o[3];
    return true;
}

void StereoPatchView(float* m)
{
    // modelView is in the game's own view space, whose axis signs we don't
    // know beyond x; apply only the sideways part of the eye offset.
    if (g_kKey[g_renderEye] != g_key) BuildK();
    m[3] += g_viewShiftX[g_renderEye]; // [0][3]
}

bool StereoWorldEyeOffset(float out[3])
{
    if (!g_cfg.shiftEyePosition || StereoPatchKey() == 0) return false;
    if (g_kKey[g_renderEye] != g_key) BuildK();
    memcpy(out, g_eyeWorld[g_renderEye], sizeof(g_eyeWorld[g_renderEye]));
    return true;
}

int StereoRenderEye() { return g_renderEye; }

bool StereoEyeRays(int eye, const float O[3], const float U[3], const float V[3], const float E[3],
                   float O2[3], float U2[3], float V2[3], float E2[3])
{
    if (StereoPatchKey() == 0) return false;
    eye = eye ? 1 : 0;
    if (g_kKey[eye] != g_key)
    {
        int saved = g_renderEye;
        g_renderEye = eye;
        BuildK();
        g_renderEye = saved;
    }
    // The game's ray for screen NDC (x, y): O + (1-ux) U + (1-uy) V with
    // u = (ndc + 1) / 2, i.e. A + x Bx + y By, the world vector per unit of
    // view depth: M (x / xs, y / ys, 1) with M = the camera's canonical axes.
    float M[3][3]; // columns: right, up, forward (world)
    for (int k = 0; k < 3; ++k)
    {
        M[k][0] = -0.5f * U[k] * g_xs;
        M[k][1] = -0.5f * V[k] * g_ys;
        M[k][2] = O[k] + 0.5f * U[k] + 0.5f * V[k];
    }
    // The eye's ray for its NDC (x', y'): eye canonical q = ((x'-ox)/sx, (y'-oy)/sy, 1),
    // in the game's canonical axes c = Rt^T q, in world M c.
    const float* R = g_tRot[eye];
    const float sx = g_pnXY[eye][0], ox = g_pnXY[eye][1], sy = g_pnXY[eye][2], oy = g_pnXY[eye][3];
    if (fabsf(sx) < 1e-6f || fabsf(sy) < 1e-6f) return false;
    const float qa[3] = { -ox / sx, -oy / sy, 1.0f }, qx[3] = { 1.0f / sx, 0, 0 }, qy[3] = { 0, 1.0f / sy, 0 };
    auto toWorld = [&](const float q[3], float out[3]) {
        float c[3];
        for (int j = 0; j < 3; ++j) c[j] = R[0 * 3 + j] * q[0] + R[1 * 3 + j] * q[1] + R[2 * 3 + j] * q[2];
        for (int k = 0; k < 3; ++k) out[k] = M[k][0] * c[0] + M[k][1] * c[1] + M[k][2] * c[2];
    };
    float A2[3], Bx2[3], By2[3];
    toWorld(qa, A2); toWorld(qx, Bx2); toWorld(qy, By2);
    for (int k = 0; k < 3; ++k)
    {
        U2[k] = -2.0f * Bx2[k];
        V2[k] = -2.0f * By2[k];
        O2[k] = A2[k] + Bx2[k] + By2[k];
        const float* e = g_eyeCanonPos[eye];
        // Minus: measured. With the plus sign the shadow's disparity came out
        // exactly mirrored (-59 px vs the feet's +59 px at a 10x eye distance);
        // with minus it sits under the feet in both eyes, head straight or turned.
        E2[k] = E[k] - (M[k][0] * e[0] + M[k][1] * e[1] + M[k][2] * e[2]);
    }
    return true;
}

bool StereoGameViewProj(float m[16], float fwd[3])
{
    if (!g_projKnown) return false;
    memcpy(m, &g_lastVP, 64);
    memcpy(fwd, g_fwd, sizeof(g_fwd));
    return true;
}

static int g_decouplePitch = -1; // [xr] decouplePitch: read once

bool StereoDecouplePitch()
{
    if (g_decouplePitch < 0)
    {
        wchar_t ini[MAX_PATH];
        wcscpy_s(ini, g_iniPath);
        // g_iniPath is the ini itself (set in StereoLoadConfig)
        g_decouplePitch = GetPrivateProfileIntW(L"xr", L"decouplePitch", 1, ini) != 0 ? 1 : 0;
        Log("[stereo] decouple pitch: %s", g_decouplePitch ? "on (the view follows only the game camera's heading)" : "off");
    }
    return g_decouplePitch == 1;
}

void StereoLevelFrame(float e[3][3])
{
    // Keep the heading, drop pitch and roll: x level, y world up, z = the
    // camera's handedness applied to x cross y (so the frame stays a proper
    // rotation of the same handedness as the game's).
    const float c[3] = { e[1][1] * e[2][2] - e[1][2] * e[2][1], e[1][2] * e[2][0] - e[1][0] * e[2][2], e[1][0] * e[2][1] - e[1][1] * e[2][0] };
    const float hand = (e[0][0] * c[0] + e[0][1] * c[1] + e[0][2] * c[2]) >= 0.0f ? 1.0f : -1.0f;
    float hx = e[0][0], hz = e[0][2];
    float l = sqrtf(hx * hx + hz * hz);
    if (l < 1e-3f)
    {
        // Rolled 90 degrees: take the heading from z instead (x = hand * y cross z).
        float zx = e[2][0], zz = e[2][2];
        const float zl = sqrtf(zx * zx + zz * zz);
        if (zl < 1e-3f) return;
        zx /= zl; zz /= zl;
        hx = hand * zz; hz = -hand * zx; l = 1.0f;
    }
    else { hx /= l; hz /= l; }
    e[0][0] = hx;          e[0][1] = 0; e[0][2] = hz;
    e[1][0] = 0;           e[1][1] = 1; e[1][2] = 0;
    e[2][0] = -hand * hz;  e[2][1] = 0; e[2][2] = hand * hx;
}
