#include <mod/amlmod.h>
#include <mod/logger.h>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <cstdlib>
#include <cstdint>
#include <vector>
#include <unordered_set>
#include <algorithm>

MYMOD(net.rnz.tacticalpolice, Tactical Police AI, 1.1, RNZ)

// ==========================================================
// ESTRUTURAS DA ENGINE (RENDERWARE / GTA SA)
// ==========================================================
struct CVector
{
    float x, y, z;
};

struct RwMatrix
{
    CVector right;
    uint32_t flags;
    CVector up;
    uint32_t pad1;
    CVector at;
    uint32_t pad2;
    CVector pos;
    uint32_t pad3;
};

struct CopTrackInfo
{
    void* ped;
    CVector lastPos;
    bool relocatedHidden;
};

// Ponteiros da libGTASA.so
static uintptr_t pGTASA = 0;
static void* hGTASA = nullptr;
static uintptr_t g_CopPedVtable = 0;

using fnFindPlayerPed = void* (*)(int playerIndex);
using fnSetAcquaintance = void (*)(int acquaintanceType, int pedType, int targetPedType);
using fnGiveWeapon = void (*)(void* ped, int weaponType, unsigned int ammo, bool likeUnused);
using fnSetCurrentWeapon = void (*)(void* ped, int weaponType);
using fnGetWeaponInfo = void* (*)(int weaponType, signed char skill);
using fnFindGroundZForCoord = float (*)(float x, float y);

static fnFindPlayerPed FindPlayerPed = nullptr;
static fnSetAcquaintance CPedType_SetAcquaintance = nullptr;
static fnGiveWeapon CPed_GiveWeapon = nullptr;
static fnSetCurrentWeapon CPed_SetCurrentWeapon = nullptr;
static fnGetWeaponInfo CWeaponInfo_GetWeaponInfo = nullptr;
static fnFindGroundZForCoord CWorld_FindGroundZForCoord = nullptr;

// ==========================================================
// CONFIGURACOES CARREGADAS DO TacticalPolice.ini
// ==========================================================
static float g_CfgCopHealth = 500.0f;
static float g_CfgCopArmor = 200.0f;
static float g_CfgPoliceCarHealth = 2000.0f;
static bool  g_CfgAntiOneShotHeadshot = true;
static bool  g_CfgAttackGroveAllies = true;
static bool  g_CfgHighAccuracy = true;
static bool  g_CfgJumpWalls = true;
static bool  g_CfgHiddenAmbush = true;
static bool  g_CfgSquadFlanking = true;

// Offsets descobertos dinamicamente (seguro para 32-bit e 64-bit)
static uintptr_t g_PedHealthOffset = 0;
static uintptr_t g_VehHealthOffset = 0;

// Controle de estado
static uint32_t g_TickCounter = 0;
static std::vector<CopTrackInfo> g_TrackedCops;
static std::unordered_set<void*> g_KnownCopSet;
static std::unordered_set<void*> g_KnownCarSet;
static std::vector<void*> g_TrackedPoliceCars;
static CVector g_LastPlayerPos = {0.0f, 0.0f, 0.0f};
static CVector g_PlayerVelocity = {0.0f, 0.0f, 0.0f};
static bool g_HasLastPlayerPos = false;

// ==========================================================
// LEITOR E CRIADOR AUTOMATICO DO TacticalPolice.ini
// ==========================================================
static void TrimString(char* str)
{
    if (!str) return;
    char* start = str;
    while (*start == ' ' || *start == '\t' || *start == '\r' || *start == '\n') start++;
    size_t len = std::strlen(start);
    while (len > 0 && (start[len - 1] == ' ' || start[len - 1] == '\t' || start[len - 1] == '\r' || start[len - 1] == '\n'))
    {
        start[--len] = '\0';
    }
    if (start != str) std::memmove(str, start, len + 1);
}

static void WriteDefaultIniFile(const char* fullPath)
{
    FILE* f = std::fopen(fullPath, "w");
    if (!f) return;

    std::fprintf(f, "; Configuracoes do TacticalPoliceAML (GTA SA Android AML 2.0)\n");
    std::fprintf(f, "[TacticalPolice]\n");
    std::fprintf(f, "CopHealth=%.1f\n", g_CfgCopHealth);
    std::fprintf(f, "CopArmor=%.1f\n", g_CfgCopArmor);
    std::fprintf(f, "PoliceCarHealth=%.1f\n", g_CfgPoliceCarHealth);
    std::fprintf(f, "AntiOneShotHeadshot=%d\n", g_CfgAntiOneShotHeadshot ? 1 : 0);
    std::fprintf(f, "AttackGroveAllies=%d\n", g_CfgAttackGroveAllies ? 1 : 0);
    std::fprintf(f, "HighAccuracy=%d\n", g_CfgHighAccuracy ? 1 : 0);
    std::fprintf(f, "JumpWalls=%d\n", g_CfgJumpWalls ? 1 : 0);
    std::fprintf(f, "HiddenAmbush=%d\n", g_CfgHiddenAmbush ? 1 : 0);
    std::fprintf(f, "SquadFlanking=%d\n", g_CfgSquadFlanking ? 1 : 0);
    std::fclose(f);
}

static void LoadOrCreateIni()
{
    char fullPath[512];
    const char* cfgDir = aml->GetConfigPath();
    if (cfgDir && cfgDir[0] != '\0')
    {
        size_t len = std::strlen(cfgDir);
        if (cfgDir[len - 1] == '/')
            std::snprintf(fullPath, sizeof(fullPath), "%sTacticalPolice.ini", cfgDir);
        else
            std::snprintf(fullPath, sizeof(fullPath), "%s/TacticalPolice.ini", cfgDir);
    }
    else
    {
        std::snprintf(fullPath, sizeof(fullPath), "/storage/emulated/0/Android/data/com.rockstargames.gtasa/configs/TacticalPolice.ini");
    }

    FILE* f = std::fopen(fullPath, "r");
    if (!f)
    {
        WriteDefaultIniFile(fullPath);
        logger->Info("Arquivo INI criado em: %s", fullPath);
        return;
    }

    char line[256];
    while (std::fgets(line, sizeof(line), f))
    {
        TrimString(line);
        if (line[0] == '\0' || line[0] == ';' || line[0] == '#' || line[0] == '[') continue;

        char* eq = std::strchr(line, '=');
        if (!eq) continue;
        *eq = '\0';
        char* key = line;
        char* val = eq + 1;
        TrimString(key);
        TrimString(val);

        if (std::strcmp(key, "CopHealth") == 0) g_CfgCopHealth = std::strtof(val, nullptr);
        else if (std::strcmp(key, "CopArmor") == 0) g_CfgCopArmor = std::strtof(val, nullptr);
        else if (std::strcmp(key, "PoliceCarHealth") == 0) g_CfgPoliceCarHealth = std::strtof(val, nullptr);
        else if (std::strcmp(key, "AntiOneShotHeadshot") == 0) g_CfgAntiOneShotHeadshot = (std::atoi(val) != 0);
        else if (std::strcmp(key, "AttackGroveAllies") == 0) g_CfgAttackGroveAllies = (std::atoi(val) != 0);
        else if (std::strcmp(key, "HighAccuracy") == 0) g_CfgHighAccuracy = (std::atoi(val) != 0);
        else if (std::strcmp(key, "JumpWalls") == 0) g_CfgJumpWalls = (std::atoi(val) != 0);
        else if (std::strcmp(key, "HiddenAmbush") == 0) g_CfgHiddenAmbush = (std::atoi(val) != 0);
        else if (std::strcmp(key, "SquadFlanking") == 0) g_CfgSquadFlanking = (std::atoi(val) != 0);
    }
    std::fclose(f);
    logger->Info("Configuracoes carregadas de: %s", fullPath);
}

// ==========================================================
// FUNCOES AUXILIARES DE ENTIDADE E FISICA
// ==========================================================
static CVector GetEntityPosition(void* entity)
{
    CVector out = {0.0f, 0.0f, 0.0f};
    if (!entity) return out;

#ifdef __aarch64__
    RwMatrix* mat = *reinterpret_cast<RwMatrix**>(reinterpret_cast<uintptr_t>(entity) + 0x20);
    if (mat) return mat->pos;
    return *reinterpret_cast<CVector*>(reinterpret_cast<uintptr_t>(entity) + 0x08);
#else
    RwMatrix* mat = *reinterpret_cast<RwMatrix**>(reinterpret_cast<uintptr_t>(entity) + 0x14);
    if (mat) return mat->pos;
    return *reinterpret_cast<CVector*>(reinterpret_cast<uintptr_t>(entity) + 0x04);
#endif
}

static void SetEntityPosition(void* entity, const CVector& pos)
{
    if (!entity) return;

#ifdef __aarch64__
    RwMatrix* mat = *reinterpret_cast<RwMatrix**>(reinterpret_cast<uintptr_t>(entity) + 0x20);
    if (mat)
    {
        mat->pos = pos;
        return;
    }
    *reinterpret_cast<CVector*>(reinterpret_cast<uintptr_t>(entity) + 0x08) = pos;
#else
    RwMatrix* mat = *reinterpret_cast<RwMatrix**>(reinterpret_cast<uintptr_t>(entity) + 0x14);
    if (mat)
    {
        mat->pos = pos;
        return;
    }
    *reinterpret_cast<CVector*>(reinterpret_cast<uintptr_t>(entity) + 0x04) = pos;
#endif
}

static CVector* GetPhysicalMoveSpeed(void* physical)
{
    if (!physical) return nullptr;
#ifdef __aarch64__
    return reinterpret_cast<CVector*>(reinterpret_cast<uintptr_t>(physical) + 0x68);
#else
    return reinterpret_cast<CVector*>(reinterpret_cast<uintptr_t>(physical) + 0x44);
#endif
}

static float Distance2D(const CVector& a, const CVector& b)
{
    float dx = a.x - b.x;
    float dy = a.y - b.y;
    return std::sqrt(dx * dx + dy * dy);
}

static uint16_t GetEntityModelIndex(void* entity)
{
    if (!entity) return 0;
#ifdef __aarch64__
    return *reinterpret_cast<uint16_t*>(reinterpret_cast<uintptr_t>(entity) + 0x2E);
#else
    return *reinterpret_cast<uint16_t*>(reinterpret_cast<uintptr_t>(entity) + 0x22);
#endif
}

static bool IsPoliceVehicleModel(uint16_t modelId)
{
    switch (modelId)
    {
        case 596: // copcarla
        case 597: // copcarsf
        case 598: // copcarvg
        case 599: // copcarrural
        case 427: // enforcer
        case 490: // fbiranch
        case 528: // fbitruck
        case 523: // copbike
        case 601: // swatvan
        case 432: // rhino
        case 433: // barracks
        case 470: // patriot
            return true;
        default:
            return false;
    }
}

static bool IsCopNearPoliceCar(const CVector& copPos)
{
    for (void* car : g_TrackedPoliceCars)
    {
        if (!car) continue;
        CVector carPos = GetEntityPosition(car);
        if (Distance2D(copPos, carPos) < 3.2f)
        {
            return true;
        }
    }
    return false;
}

// ==========================================================
// VIDA ALTA, COLETE E ANTI-HEADSHOT FATAL
// ==========================================================
static void BuffCopHealthAndArmor(void* cop)
{
    if (!cop) return;
    uintptr_t base = reinterpret_cast<uintptr_t>(cop);

    if (g_PedHealthOffset == 0)
    {
#ifdef __aarch64__
        const uintptr_t startOff = 0x560;
        const uintptr_t endOff   = 0x7C0;
#else
        const uintptr_t startOff = 0x460;
        const uintptr_t endOff   = 0x660;
#endif
        for (uintptr_t off = startOff; off <= endOff; off += 4)
        {
            float hp = *reinterpret_cast<float*>(base + off);
            float maxHp = *reinterpret_cast<float*>(base + off + 4);
            if (std::fabs(hp - 100.0f) < 0.01f && std::fabs(maxHp - 100.0f) < 0.01f)
            {
                g_PedHealthOffset = off;
                logger->Info("Offset de vida do CPed detectado: 0x%X", (unsigned int)off);
                break;
            }
        }
    }

    if (g_PedHealthOffset != 0)
    {
        float* pHealth    = reinterpret_cast<float*>(base + g_PedHealthOffset);
        float* pMaxHealth = reinterpret_cast<float*>(base + g_PedHealthOffset + 4);
        float* pArmour    = reinterpret_cast<float*>(base + g_PedHealthOffset + 8);

        if (*pHealth > 1.0f && *pHealth <= 150.0f)
        {
            *pHealth = g_CfgCopHealth;
            *pMaxHealth = g_CfgCopHealth;
            if (*pArmour < g_CfgCopArmor) *pArmour = g_CfgCopArmor;
        }
    }
}

static float GetCopCurrentHealth(void* cop)
{
    if (!cop || g_PedHealthOffset == 0) return 0.0f;
    return *reinterpret_cast<float*>(reinterpret_cast<uintptr_t>(cop) + g_PedHealthOffset);
}

static void BuffPoliceCarHealth(void* car)
{
    if (!car) return;
    uintptr_t base = reinterpret_cast<uintptr_t>(car);

    if (g_VehHealthOffset == 0)
    {
        for (uintptr_t off = 0x160; off <= 0x360; off += 4)
        {
            float hp = *reinterpret_cast<float*>(base + off);
            if (std::fabs(hp - 1000.0f) < 0.01f)
            {
                g_VehHealthOffset = off;
                logger->Info("Offset de lataria da viatura detectado: 0x%X", (unsigned int)off);
                break;
            }
        }
    }

    if (g_VehHealthOffset != 0)
    {
        float* pCarHp = reinterpret_cast<float*>(base + g_VehHealthOffset);
        if (*pCarHp >= 900.0f && *pCarHp <= 1100.0f)
        {
            *pCarHp = g_CfgPoliceCarHealth;
        }
    }
}

// ==========================================================
// MIRA PRECISA E HOSTILIDADE CONTRA ALIADOS DA GROVE
// ==========================================================
static void UpgradePoliceAccuracyAndWeapons()
{
    if (!g_CfgHighAccuracy || !CWeaponInfo_GetWeaponInfo) return;

    const int weapons[] = {22, 25, 28, 29, 31, 32};
    for (int wep : weapons)
    {
        void* info = CWeaponInfo_GetWeaponInfo(wep, 1);
        if (!info) continue;

        uintptr_t base = reinterpret_cast<uintptr_t>(info);
        float* targetRange = reinterpret_cast<float*>(base + 0x08);
        float* weaponRange = reinterpret_cast<float*>(base + 0x0C);

        if (*targetRange > 5.0f && *targetRange < 90.0f) *targetRange += 20.0f;
        if (*weaponRange > 5.0f && *weaponRange < 100.0f) *weaponRange += 20.0f;

        for (uintptr_t off = 0x20; off <= 0x60; off += 4)
        {
            float* val = reinterpret_cast<float*>(base + off);
            if (*val >= 0.4f && *val <= 1.25f)
            {
                *val = 1.90f;
            }
        }
    }
}

static void ApplyPoliceAlliesHostility()
{
    if (!g_CfgAttackGroveAllies || !CPedType_SetAcquaintance) return;
    CPedType_SetAcquaintance(4, 6, 8);
    CPedType_SetAcquaintance(4, 6, 15);
}

// ==========================================================
// IA TATICA: EMBOSCADA ESCONDIDA, CERCO E PULAR MUROS
// ==========================================================
static void ProcessSmartPoliceAI(void* playerPed)
{
    if (!playerPed || g_TrackedCops.empty()) return;

    CVector playerPos = GetEntityPosition(playerPed);

    if (g_HasLastPlayerPos)
    {
        g_PlayerVelocity.x = playerPos.x - g_LastPlayerPos.x;
        g_PlayerVelocity.y = playerPos.y - g_LastPlayerPos.y;
        g_PlayerVelocity.z = 0.0f;
    }
    g_LastPlayerPos = playerPos;
    g_HasLastPlayerPos = true;

    float speed = std::sqrt(g_PlayerVelocity.x * g_PlayerVelocity.x + g_PlayerVelocity.y * g_PlayerVelocity.y);
    CVector dir = {0.0f, 1.0f, 0.0f};
    if (speed > 0.15f)
    {
        dir.x = g_PlayerVelocity.x / speed;
        dir.y = g_PlayerVelocity.y / speed;
    }

    CVector side = {-dir.y, dir.x, 0.0f};
    int activeCount = (int)g_TrackedCops.size();

    for (int i = 0; i < activeCount; i++)
    {
        CopTrackInfo& entry = g_TrackedCops[i];
        void* cop = entry.ped;
        if (!cop || cop == playerPed) continue;

        CVector copPos = GetEntityPosition(cop);
        float distToPlayer = Distance2D(copPos, playerPos);

        if (distToPlayer > 150.0f || distToPlayer < 1.2f)
        {
            entry.lastPos = copPos;
            continue;
        }

        // 1. Arsenal pesado e compativel com drive-by (MP5, Micro Uzi, M4, Shotgun)
        if (CPed_GiveWeapon && CPed_SetCurrentWeapon && activeCount >= 2)
        {
            int wep = 29; // MP5
            if (activeCount >= 5 && (i % 3 == 0)) wep = 31; // M4
            else if (distToPlayer < 18.0f && (i % 2 == 1)) wep = 25; // Shotgun
            else if (i % 2 == 0) wep = 28; // Micro Uzi

            CPed_GiveWeapon(cop, wep, 999, false);
            CPed_SetCurrentWeapon(cop, wep);
        }

        bool inOrNearCar = IsCopNearPoliceCar(copPos);

        // 2. Spawn/emboscada em pontos escondidos (retaguarda, becos laterais e frente)
        if (g_CfgHiddenAmbush && !inOrNearCar && !entry.relocatedHidden && distToPlayer > 32.0f && distToPlayer < 115.0f && CWorld_FindGroundZForCoord)
        {
            entry.relocatedHidden = true;
            int sector = i % 4;
            CVector candidate = copPos;

            if (sector == 0)
            {
                // Emboscada a frente da rota
                candidate.x = playerPos.x + dir.x * 36.0f + side.x * 13.0f;
                candidate.y = playerPos.y + dir.y * 36.0f + side.y * 13.0f;
            }
            else if (sector == 1)
            {
                // Beco / flanco esquerdo
                candidate.x = playerPos.x - side.x * 30.0f + dir.x * 6.0f;
                candidate.y = playerPos.y - side.y * 30.0f + dir.y * 6.0f;
            }
            else if (sector == 2)
            {
                // Beco / flanco direito
                candidate.x = playerPos.x + side.x * 30.0f + dir.x * 6.0f;
                candidate.y = playerPos.y + side.y * 30.0f + dir.y * 6.0f;
            }
            else
            {
                // Retaguarda (atras do jogador)
                candidate.x = playerPos.x - dir.x * 28.0f + side.x * 9.0f;
                candidate.y = playerPos.y - dir.y * 28.0f + side.y * 9.0f;
            }

            float groundZ = CWorld_FindGroundZForCoord(candidate.x, candidate.y);
            if (groundZ > 1.5f && std::fabs(groundZ - playerPos.z) < 5.0f)
            {
                candidate.z = groundZ + 1.0f;
                SetEntityPosition(cop, candidate);
                copPos = candidate;
            }
        }

        // 3. Pular muros e grades quando bloqueado na perseguicao a pe
        float movedDist = Distance2D(copPos, entry.lastPos);
        if (g_CfgJumpWalls && !inOrNearCar && distToPlayer > 4.5f && distToPlayer < 50.0f && movedDist < 0.28f)
        {
            CVector* moveSpd = GetPhysicalMoveSpeed(cop);
            if (moveSpd)
            {
                float spdSq = moveSpd->x * moveSpd->x + moveSpd->y * moveSpd->y + moveSpd->z * moveSpd->z;
                if (spdSq < 1.2f && std::fabs(moveSpd->z) < 0.05f)
                {
                    float toPlayerX = (playerPos.x - copPos.x) / distToPlayer;
                    float toPlayerY = (playerPos.y - copPos.y) / distToPlayer;
                    moveSpd->z = 0.24f;
                    moveSpd->x = toPlayerX * 0.14f;
                    moveSpd->y = toPlayerY * 0.14f;
                }
            }
        }

        // 4. Flanqueamento em esquadrao
        if (g_CfgSquadFlanking && !inOrNearCar && distToPlayer > 12.0f && distToPlayer < 45.0f)
        {
            int flankRole = i % 3;
            float lateral = (flankRole == 1) ? -0.45f : ((flankRole == 2) ? 0.45f : 0.0f);
            if (lateral != 0.0f)
            {
                CVector flankPos = {
                    copPos.x + side.x * lateral,
                    copPos.y + side.y * lateral,
                    copPos.z
                };
                SetEntityPosition(cop, flankPos);
                copPos = flankPos;
            }
        }

        entry.lastPos = copPos;
    }
}

// ==========================================================
// REGISTRO SEGURO DE POLICIAIS E VIATURAS
// ==========================================================
static void RegisterCopIfNeeded(void* ped)
{
    if (!ped) return;
    if (g_KnownCopSet.find(ped) == g_KnownCopSet.end())
    {
        if (g_KnownCopSet.size() < 64)
        {
            g_KnownCopSet.insert(ped);
            BuffCopHealthAndArmor(ped);

            CopTrackInfo info;
            info.ped = ped;
            info.lastPos = GetEntityPosition(ped);
            info.relocatedHidden = false;
            g_TrackedCops.push_back(info);
        }
    }
}

// ==========================================================
// HOOKS NA libGTASA.so
// ==========================================================
DECL_HOOKv(CPed_ProcessControl, void* self)
{
    CPed_ProcessControl(self);

    if (!self) return;
    if (g_CopPedVtable != 0 && *reinterpret_cast<uintptr_t*>(self) == g_CopPedVtable)
    {
        RegisterCopIfNeeded(self);
    }
}

DECL_HOOKv(CCopPed_ProcessControl, void* self)
{
    CCopPed_ProcessControl(self);
    RegisterCopIfNeeded(self);
}

DECL_HOOKv(CAutomobile_ProcessControl, void* self)
{
    CAutomobile_ProcessControl(self);

    if (!self) return;
    if (g_KnownCarSet.find(self) == g_KnownCarSet.end())
    {
        uint16_t modelId = GetEntityModelIndex(self);
        CVector carPos = GetEntityPosition(self);
        bool isCopVehicle = IsPoliceVehicleModel(modelId);

        if (!isCopVehicle)
        {
            for (const auto& entry : g_TrackedCops)
            {
                if (entry.ped && Distance2D(GetEntityPosition(entry.ped), carPos) < 1.8f)
                {
                    isCopVehicle = true;
                    break;
                }
            }
        }

        if (isCopVehicle && g_KnownCarSet.size() < 48)
        {
            g_KnownCarSet.insert(self);
            g_TrackedPoliceCars.push_back(self);
            BuffPoliceCarHealth(self);
        }
    }
}

DECL_HOOK(bool, CPedDamageResponseCalculator_ComputeWillKillPed, void* self, void* ped, uint8_t* pedPieceType, bool bSomething)
{
    bool willKill = CPedDamageResponseCalculator_ComputeWillKillPed(self, ped, pedPieceType, bSomething);

    if (g_CfgAntiOneShotHeadshot && willKill && ped && g_KnownCopSet.find(ped) != g_KnownCopSet.end())
    {
        if (GetCopCurrentHealth(ped) > 65.0f)
        {
            return false;
        }
    }
    return willKill;
}

DECL_HOOKv(CPed_RemoveBodyPart, void* self, int bodyPart, int direction)
{
    // Impede decapitação/explosão instantânea da cabeça (bodyPart == 9) nos policiais com vida alta
    if (g_CfgAntiOneShotHeadshot && bodyPart == 9 && self && g_KnownCopSet.find(self) != g_KnownCopSet.end())
    {
        if (GetCopCurrentHealth(self) > 65.0f)
        {
            return;
        }
    }
    CPed_RemoveBodyPart(self, bodyPart, direction);
}

DECL_HOOKv(CGame_Process)
{
    CGame_Process();

    g_TickCounter++;

    if ((g_TickCounter % 25) == 0)
    {
        ApplyPoliceAlliesHostility();

        void* playerPed = FindPlayerPed ? FindPlayerPed(0) : nullptr;
        if (playerPed)
        {
            ProcessSmartPoliceAI(playerPed);
        }

        if ((g_TickCounter % 300) == 0)
        {
            g_TrackedCops.clear();
            g_KnownCopSet.clear();
            g_KnownCarSet.clear();
            g_TrackedPoliceCars.clear();
        }
    }
}

// ==========================================================
// INICIALIZACAO DO MOD NO AML 2.0
// ==========================================================
extern "C" void OnModLoad()
{
    logger->SetTag("TacticalPoliceAML");
    LoadOrCreateIni();

    pGTASA = aml->GetLib("libGTASA.so");
    hGTASA = aml->GetLibHandle("libGTASA.so");

    if (!pGTASA || !hGTASA)
    {
        logger->Error("Nao foi possivel localizar libGTASA.so!");
        return;
    }

    uintptr_t symCopVtable = aml->GetSym(hGTASA, "_ZTV7CCopPed");
    if (symCopVtable)
    {
        g_CopPedVtable = symCopVtable + (2 * sizeof(void*));
        logger->Info("Vtable CCopPed encontrada: 0x%X", (unsigned int)g_CopPedVtable);
    }

    FindPlayerPed              = reinterpret_cast<fnFindPlayerPed>(aml->GetSym(hGTASA, "_Z13FindPlayerPedi"));
    CPedType_SetAcquaintance   = reinterpret_cast<fnSetAcquaintance>(aml->GetSym(hGTASA, "_ZN8CPedType15SetAcquaintanceEi8ePedTypei"));
    CPed_GiveWeapon            = reinterpret_cast<fnGiveWeapon>(aml->GetSym(hGTASA, "_ZN4CPed10GiveWeaponE11eWeaponTypejb"));
    CPed_SetCurrentWeapon      = reinterpret_cast<fnSetCurrentWeapon>(aml->GetSym(hGTASA, "_ZN4CPed16SetCurrentWeaponE11eWeaponType"));
    CWeaponInfo_GetWeaponInfo  = reinterpret_cast<fnGetWeaponInfo>(aml->GetSym(hGTASA, "_ZN11CWeaponInfo13GetWeaponInfoE11eWeaponTypea"));
    CWorld_FindGroundZForCoord = reinterpret_cast<fnFindGroundZForCoord>(aml->GetSym(hGTASA, "_ZN6CWorld19FindGroundZForCoordEff"));

    uintptr_t symPedProcess  = aml->GetSym(hGTASA, "_ZN4CPed14ProcessControlEv");
    uintptr_t symCopProcess  = aml->GetSym(hGTASA, "_ZN7CCopPed14ProcessControlEv");
    uintptr_t symAutoProcess = aml->GetSym(hGTASA, "_ZN11CAutomobile14ProcessControlEv");
    uintptr_t symGameProcess = aml->GetSym(hGTASA, "_ZN5CGame7ProcessEv");
    uintptr_t symWillKill    = aml->GetSym(hGTASA, "_ZN28CPedDamageResponseCalculator18ComputeWillKillPedEP4CPedRhb");
    uintptr_t symRemBodyPart = aml->GetSym(hGTASA, "_ZN4CPed14RemoveBodyPartEii");

    if (symPedProcess)
    {
        HOOK(CPed_ProcessControl, symPedProcess);
        logger->Info("Hook CPed::ProcessControl ativado!");
    }
    if (symCopProcess)
    {
        HOOK(CCopPed_ProcessControl, symCopProcess);
        logger->Info("Hook CCopPed::ProcessControl ativado!");
    }
    if (symAutoProcess)
    {
        HOOK(CAutomobile_ProcessControl, symAutoProcess);
        logger->Info("Hook CAutomobile::ProcessControl (2000 HP viaturas) ativado!");
    }
    if (symGameProcess)
    {
        HOOK(CGame_Process, symGameProcess);
        logger->Info("Hook CGame::Process ativado!");
    }
    if (symWillKill)
    {
        HOOK(CPedDamageResponseCalculator_ComputeWillKillPed, symWillKill);
        logger->Info("Hook ComputeWillKillPed (anti-headshot) ativado!");
    }
    if (symRemBodyPart)
    {
        HOOK(CPed_RemoveBodyPart, symRemBodyPart);
        logger->Info("Hook CPed::RemoveBodyPart (anti-decapitacao) ativado!");
    }

    ApplyPoliceAlliesHostility();
    UpgradePoliceAccuracyAndWeapons();
    logger->Info("TacticalPoliceAML v1.1 pronto e ativo!");
}
