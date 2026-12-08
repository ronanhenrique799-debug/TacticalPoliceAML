#include <mod/amlmod.h>
#include <mod/logger.h>
#include <cmath>
#include <cstdint>
#include <vector>
#include <unordered_set>
#include <algorithm>

MYMOD(net.rnz.tacticalpolice, Tactical Police AI, 1.0, RNZ)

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
    bool initialized;
    bool relocatedHidden;
};

// Ponteiros da libGTASA.so
static uintptr_t pGTASA = 0;
static void* hGTASA = nullptr;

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

// Offsets descobertos dinamicamente (seguro para 32-bit e 64-bit)
static uintptr_t g_PedHealthOffset = 0;
static uintptr_t g_VehHealthOffset = 0;

// Controle de estado
static uint32_t g_TickCounter = 0;
static std::vector<CopTrackInfo> g_TrackedCops;
static std::unordered_set<void*> g_KnownCopSet;
static CVector g_LastPlayerPos = {0.0f, 0.0f, 0.0f};
static CVector g_PlayerVelocity = {0.0f, 0.0f, 0.0f};
static bool g_HasLastPlayerPos = false;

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

static bool IsPoliceVehicleModel(int modelId)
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

// ==========================================================
// VIDA ALTA (450 HP + 200 COLETE) E SEM MORTE FACIL NO HEADSHOT
// ==========================================================
static void BuffCopHealthAndArmor(void* cop)
{
    if (!cop) return;
    uintptr_t base = reinterpret_cast<uintptr_t>(cop);

    if (g_PedHealthOffset == 0)
    {
#ifdef __aarch64__
        const uintptr_t startOff = 0x580;
        const uintptr_t endOff   = 0x7A0;
#else
        const uintptr_t startOff = 0x480;
        const uintptr_t endOff   = 0x640;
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
            *pHealth = 450.0f;
            *pMaxHealth = 450.0f;
            if (*pArmour < 200.0f) *pArmour = 200.0f;
        }
    }
}

static float GetCopCurrentHealth(void* cop)
{
    if (!cop || g_PedHealthOffset == 0) return 0.0f;
    return *reinterpret_cast<float*>(reinterpret_cast<uintptr_t>(cop) + g_PedHealthOffset);
}

// ==========================================================
// MIRA PRECISA E ALCANCE TATICO (CWeaponInfo)
// ==========================================================
static void UpgradePoliceAccuracyAndWeapons()
{
    if (!CWeaponInfo_GetWeaponInfo) return;

    // 22: Colt45, 25: Shotgun, 28: Uzi, 29: MP5, 31: M4, 32: Tec9
    const int weapons[] = {22, 25, 28, 29, 31, 32};
    for (int wep : weapons)
    {
        void* info = CWeaponInfo_GetWeaponInfo(wep, 1);
        if (!info) continue;

        uintptr_t base = reinterpret_cast<uintptr_t>(info);
        float* targetRange = reinterpret_cast<float*>(base + 0x08);
        float* weaponRange = reinterpret_cast<float*>(base + 0x0C);

        if (*targetRange > 5.0f && *targetRange < 90.0f) *targetRange += 18.0f;
        if (*weaponRange > 5.0f && *weaponRange < 100.0f) *weaponRange += 18.0f;

        // Varre faixa segura de floats de precisao (0.2 a 2.5) para melhorar mira sem alterar dano
        for (uintptr_t off = 0x20; off <= 0x60; off += 4)
        {
            float* val = reinterpret_cast<float*>(base + off);
            if (*val >= 0.4f && *val <= 1.25f)
            {
                *val = 1.85f;
            }
        }
    }
}

static void ApplyPoliceAlliesHostility()
{
    if (!CPedType_SetAcquaintance) return;
    // Policia (6) ataca aliados da Grove (8) e aliados de scripts (15)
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

    // Vetor lateral (perpendicular) para flanqueamento e becos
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

        // 1. Arsenal para drive-by e combate pesado (MP5, Micro Uzi, M4, Shotgun)
        if (CPed_GiveWeapon && CPed_SetCurrentWeapon && activeCount >= 2)
        {
            int wep = 29; // MP5 (funciona em drive-by e a pe)
            if (activeCount >= 5 && (i % 3 == 0)) wep = 31; // M4 para reforco pesado
            else if (distToPlayer < 18.0f && (i % 2 == 1)) wep = 25; // Shotgun perto
            else if (i % 2 == 0) wep = 28; // Micro Uzi

            CPed_GiveWeapon(cop, wep, 999, false);
            CPed_SetCurrentWeapon(cop, wep);
        }

        // 2. Spawn/reposicionamento em lugares escondidos (retaguarda, becos laterais e frente)
        if (!entry.relocatedHidden && distToPlayer > 36.0f && distToPlayer < 110.0f && CWorld_FindGroundZForCoord)
        {
            entry.relocatedHidden = true;
            int sector = i % 4;
            CVector candidate = copPos;

            if (sector == 0)
            {
                // Emboscada oculta a frente da rota de fuga
                candidate.x = playerPos.x + dir.x * 38.0f + side.x * 14.0f;
                candidate.y = playerPos.y + dir.y * 38.0f + side.y * 14.0f;
            }
            else if (sector == 1)
            {
                // Flanco esquerdo escondido (beco / esquina)
                candidate.x = playerPos.x - side.x * 34.0f + dir.x * 8.0f;
                candidate.y = playerPos.y - side.y * 34.0f + dir.y * 8.0f;
            }
            else if (sector == 2)
            {
                // Flanco direito escondido (beco / esquina)
                candidate.x = playerPos.x + side.x * 34.0f + dir.x * 8.0f;
                candidate.y = playerPos.y + side.y * 34.0f + dir.y * 8.0f;
            }
            else
            {
                // Retaguarda (atras do jogador, onde normalmente nao dao spawn)
                candidate.x = playerPos.x - dir.x * 32.0f + side.x * 10.0f;
                candidate.y = playerPos.y - dir.y * 32.0f + side.y * 10.0f;
            }

            float groundZ = CWorld_FindGroundZForCoord(candidate.x, candidate.y);
            if (groundZ > 1.0f && std::fabs(groundZ - playerPos.z) < 5.5f)
            {
                candidate.z = groundZ + 1.0f;
                SetEntityPosition(cop, candidate);
                copPos = candidate;
            }
        }

        // 3. Pular muros / obstaculos quando o policial fica travado perseguindo a pe
        float movedDist = Distance2D(copPos, entry.lastPos);
        if (distToPlayer > 5.0f && distToPlayer < 48.0f && movedDist < 0.25f)
        {
            CVector* moveSpd = GetPhysicalMoveSpeed(cop);
            if (moveSpd)
            {
                float spdSq = moveSpd->x * moveSpd->x + moveSpd->y * moveSpd->y + moveSpd->z * moveSpd->z;
                if (spdSq < 1.2f && std::fabs(moveSpd->z) < 0.05f)
                {
                    float toPlayerX = (playerPos.x - copPos.x) / distToPlayer;
                    float toPlayerY = (playerPos.y - copPos.y) / distToPlayer;
                    moveSpd->z = 0.17f;
                    moveSpd->x = toPlayerX * 0.11f;
                    moveSpd->y = toPlayerY * 0.11f;
                }
            }
        }

        // 4. Cerco em esquadrao durante a perseguicao
        if (distToPlayer > 14.0f && distToPlayer < 45.0f)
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
// HOOKS NA libGTASA.so
// ==========================================================
DECL_HOOKv(CCopPed_ProcessControl, void* self)
{
    CCopPed_ProcessControl(self);

    if (!self) return;

    if (g_KnownCopSet.find(self) == g_KnownCopSet.end())
    {
        if (g_KnownCopSet.size() < 48)
        {
            g_KnownCopSet.insert(self);
            BuffCopHealthAndArmor(self);

            CopTrackInfo info;
            info.ped = self;
            info.lastPos = GetEntityPosition(self);
            info.initialized = true;
            info.relocatedHidden = false;
            g_TrackedCops.push_back(info);
        }
    }
}

DECL_HOOKv(CAutomobile_Ctor, void* self, int modelIndex, unsigned char createdBy, bool bSetupSuspensionLines)
{
    CAutomobile_Ctor(self, modelIndex, createdBy, bSetupSuspensionLines);

    if (!self || !IsPoliceVehicleModel(modelIndex)) return;

    uintptr_t base = reinterpret_cast<uintptr_t>(self);
    if (g_VehHealthOffset == 0)
    {
        for (uintptr_t off = 0x160; off <= 0x340; off += 4)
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
            *pCarHp = 2000.0f;
        }
    }
}

DECL_HOOK(bool, CPedDamageResponseCalculator_ComputeWillKillPed, void* self, void* ped, uint8_t* pedPieceType, bool bSomething)
{
    bool willKill = CPedDamageResponseCalculator_ComputeWillKillPed(self, ped, pedPieceType, bSomething);

    // Impede morte instantanea por 1 tiro na cabeca nos policiais enquanto tiverem vida alta
    if (willKill && ped && g_KnownCopSet.find(ped) != g_KnownCopSet.end())
    {
        if (GetCopCurrentHealth(ped) > 65.0f)
        {
            return false;
        }
    }
    return willKill;
}

DECL_HOOKv(CGame_Process)
{
    CGame_Process();

    g_TickCounter++;

    if ((g_TickCounter % 30) == 0)
    {
        ApplyPoliceAlliesHostility();

        void* playerPed = FindPlayerPed ? FindPlayerPed(0) : nullptr;
        if (playerPed)
        {
            ProcessSmartPoliceAI(playerPed);
        }

        // Limpa cache periodicamente para nao acumular ponteiros antigos
        if ((g_TickCounter % 300) == 0)
        {
            g_TrackedCops.clear();
            g_KnownCopSet.clear();
        }
    }
}

// ==========================================================
// INICIALIZACAO DO MOD NO AML 2.0
// ==========================================================
extern "C" void OnModLoad()
{
    logger->SetTag("TacticalPoliceAML");

    pGTASA = aml->GetLib("libGTASA.so");
    hGTASA = aml->GetLibHandle("libGTASA.so");

    if (!pGTASA || !hGTASA)
    {
        logger->Error("Nao foi possivel localizar libGTASA.so!");
        return;
    }

    FindPlayerPed              = reinterpret_cast<fnFindPlayerPed>(aml->GetSym(hGTASA, "_Z13FindPlayerPedi"));
    CPedType_SetAcquaintance   = reinterpret_cast<fnSetAcquaintance>(aml->GetSym(hGTASA, "_ZN8CPedType15SetAcquaintanceEi8ePedTypei"));
    CPed_GiveWeapon            = reinterpret_cast<fnGiveWeapon>(aml->GetSym(hGTASA, "_ZN4CPed10GiveWeaponE11eWeaponTypejb"));
    CPed_SetCurrentWeapon      = reinterpret_cast<fnSetCurrentWeapon>(aml->GetSym(hGTASA, "_ZN4CPed16SetCurrentWeaponE11eWeaponType"));
    CWeaponInfo_GetWeaponInfo  = reinterpret_cast<fnGetWeaponInfo>(aml->GetSym(hGTASA, "_ZN11CWeaponInfo13GetWeaponInfoE11eWeaponTypea"));
    CWorld_FindGroundZForCoord = reinterpret_cast<fnFindGroundZForCoord>(aml->GetSym(hGTASA, "_ZN6CWorld19FindGroundZForCoordEff"));

    uintptr_t symCopProcess  = aml->GetSym(hGTASA, "_ZN7CCopPed14ProcessControlEv");
    uintptr_t symGameProcess = aml->GetSym(hGTASA, "_ZN5CGame7ProcessEv");
    uintptr_t symAutoCtor    = aml->GetSym(hGTASA, "_ZN11CAutomobileC1Eihb");
    if (!symAutoCtor) symAutoCtor = aml->GetSym(hGTASA, "_ZN11CAutomobileC2Eihb");
    uintptr_t symWillKill    = aml->GetSym(hGTASA, "_ZN28CPedDamageResponseCalculator18ComputeWillKillPedEP4CPedRhb");

    if (symCopProcess)
    {
        HOOK(CCopPed_ProcessControl, symCopProcess);
        logger->Info("Hook CCopPed::ProcessControl ativado!");
    }

    if (symGameProcess)
    {
        HOOK(CGame_Process, symGameProcess);
        logger->Info("Hook CGame::Process ativado!");
    }

    if (symAutoCtor)
    {
        HOOK(CAutomobile_Ctor, symAutoCtor);
        logger->Info("Hook CAutomobile (viaturas 2000 HP) ativado!");
    }

    if (symWillKill)
    {
        HOOK(CPedDamageResponseCalculator_ComputeWillKillPed, symWillKill);
        logger->Info("Hook anti-headshot fatal ativado!");
    }

    ApplyPoliceAlliesHostility();
    UpgradePoliceAccuracyAndWeapons();
    logger->Info("TacticalPoliceAML carregado com sucesso!");
}
