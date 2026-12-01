#include <mod/amlmod.h>
#include <mod/logger.h>
#include <mod/config.h>
#include <stdint.h>
#include <stdio.h>
#include <math.h>

MYMODCFG(local.grovedriveby, GroveDriveby, 1.0, user)

// ===================== AJUSTES (edite aqui) =====================
// ETAPA 1 = so detecta os membros no carro e mostra uma mensagem ao buzinar
// ETAPA 2 = + escolhe o alvo (pedestre/carro mais perto) e informa na mensagem
// ETAPA 3 = + manda o drive-by de verdade
#define STAGE        1
#define MAX_DIST     60.0f
#define COOLDOWN_MS  4000
// ================================================================

typedef void*   (*GetPad_t)(int);
typedef uint8_t (*HornJustDown_t)(void* pad);
typedef uint8_t (*IsAlive_t)(void* ped);
typedef void    (*Help_t)(const char*, uint16_t*, bool, bool, bool, unsigned);
typedef void*   (*TaskNew_t)(unsigned);
typedef void*   (*DriveByCtor_t)(void* self, void* target, const float* pos, float abortRange, int8_t freq, int8_t style, bool rhs);
typedef void    (*AddTask_t)(void* intelligence, void* task, bool);

static GetPad_t       GetPad;
static HornJustDown_t HornJustDown;
static IsAlive_t      IsAlive;
static Help_t         SetHelpMessage;
static TaskNew_t      TaskNew;
static DriveByCtor_t  DriveByCtor;
static AddTask_t      AddTaskPrimaryMaybeInGroup;
static uint32_t*      g_timeMs   = nullptr;
static uint8_t**      g_pedPool  = nullptr;
static uint8_t**      g_vehPool  = nullptr;
static uint32_t       g_lastCmd  = 0;
static bool           g_everCmd  = false;

static const int GROVE_MODELS[] = { 105, 106, 107 };

static bool IsGrove(int model)
{
    for(unsigned i = 0; i < sizeof(GROVE_MODELS) / sizeof(GROVE_MODELS[0]); ++i)
        if(GROVE_MODELS[i] == model) return true;
    return false;
}

static void Say(const char* txt)
{
    uint16_t wide[96];
    int i = 0;
    for(; txt[i] && i < 95; ++i) wide[i] = (uint16_t)(uint8_t)txt[i];
    wide[i] = 0;
    SetHelpMessage("GRVDB", wide, true, false, false, 3000);
}

static void GetPos(void* ent, float* out)
{
    uint8_t* e = (uint8_t*)ent;
    uint8_t* m = *(uint8_t**)(e + 0x14);
    const float* p = m ? (const float*)(m + 0x30) : (const float*)(e + 4);
    out[0] = p[0]; out[1] = p[1]; out[2] = p[2];
}

#if STAGE >= 2
static void* FindTarget(uint8_t* playerPed, uint8_t* playerVeh, void** members, int nMembers, bool* isVehicle, float* outDist)
{
    float me[3];
    GetPos(playerPed, me);
    void* best = nullptr;
    float bestD2 = MAX_DIST * MAX_DIST;
    *isVehicle = false;

    uint8_t* pool = g_pedPool ? *g_pedPool : nullptr;
    if(pool)
    {
        uint8_t* objects = *(uint8_t**)(pool + 0);
        uint8_t* flags   = *(uint8_t**)(pool + 4);
        int size         = *(int*)(pool + 8);
        if(objects && flags && size > 0)
        {
            if(size > 140) size = 140;
            for(int i = 0; i < size; ++i)
            {
                if(flags[i] & 0x80) continue;
                uint8_t* ped = objects + (size_t)i * 0x7CC;
                if(ped == playerPed) continue;
                bool mine = false;
                for(int k = 0; k < nMembers; ++k) if(members[k] == ped) mine = true;
                if(mine) continue;
                if(IsGrove(*(uint16_t*)(ped + 0x26))) continue;
                if(*(void**)(ped + 0x590)) continue;
                if(!IsAlive(ped)) continue;
                float p[3]; GetPos(ped, p);
                float dx = p[0] - me[0], dy = p[1] - me[1], dz = p[2] - me[2];
                float d2 = dx * dx + dy * dy + dz * dz;
                if(d2 < bestD2) { bestD2 = d2; best = ped; *isVehicle = false; }
            }
        }
    }

    pool = g_vehPool ? *g_vehPool : nullptr;
    if(pool)
    {
        uint8_t* objects = *(uint8_t**)(pool + 0);
        uint8_t* flags   = *(uint8_t**)(pool + 4);
        int size         = *(int*)(pool + 8);
        if(objects && flags && size > 0)
        {
            if(size > 110) size = 110;
            for(int i = 0; i < size; ++i)
            {
                if(flags[i] & 0x80) continue;
                uint8_t* veh = objects + (size_t)i * 0xA2C;
                if(veh == playerVeh) continue;
                float p[3]; GetPos(veh, p);
                float dx = p[0] - me[0], dy = p[1] - me[1], dz = p[2] - me[2];
                float d2 = dx * dx + dy * dy + dz * dz;
                if(d2 < bestD2) { bestD2 = d2; best = veh; *isVehicle = true; }
            }
        }
    }
    *outDist = best ? sqrtf(bestD2) : 0.0f;
    return best;
}
#endif

DECL_HOOKv(PlayerPed_ProcessControl, void* self)
{
    PlayerPed_ProcessControl(self);

    uint8_t* ped = (uint8_t*)self;
    void* pad = GetPad(0);
    if(!pad || !HornJustDown(pad)) return;

    uint32_t now = *g_timeMs;
    if(g_everCmd && (now - g_lastCmd) < COOLDOWN_MS) return;

    uint8_t* veh = *(uint8_t**)(ped + 0x590);
    if(!veh) return;

    void* seats[9];
    seats[0] = *(void**)(veh + 0x464);
    for(int i = 0; i < 8; ++i) seats[1 + i] = *(void**)(veh + 0x468 + 4 * i);

    void* members[8]; int seatIdx[8]; int n = 0;
    for(int s = 0; s < 9 && n < 8; ++s)
    {
        void* o = seats[s];
        if(!o || o == self) continue;
        if(!IsGrove(*(uint16_t*)((uint8_t*)o + 0x26))) continue;
        if(!IsAlive(o)) continue;
        members[n] = o; seatIdx[n] = s; ++n;
    }
    g_everCmd = true; g_lastCmd = now;

    char msg[96];
    if(n == 0) { Say("Nenhum membro da Grove no carro."); return; }

#if STAGE == 1
    snprintf(msg, sizeof(msg), "Grove no carro: %d. (etapa 1: so deteccao)", n);
    Say(msg);
#else
    bool isVeh = false; float dist = 0;
    void* target = FindTarget(ped, veh, members, n, &isVeh, &dist);
    if(!target) { snprintf(msg, sizeof(msg), "Grove no carro: %d. Nenhum alvo por perto.", n); Say(msg); return; }
  #if STAGE == 2
    snprintf(msg, sizeof(msg), "Grove: %d. Alvo: %s a %d m. (etapa 2)", n, isVeh ? "CARRO" : "PEDESTRE", (int)dist);
    Say(msg);
  #else
    int sent = 0;
    for(int k = 0; k < n; ++k)
    {
        if(seatIdx[k] == 0) continue;
        bool rhs = (seatIdx[k] != 2);
        void* task = TaskNew(0x80);
        if(!task) continue;
        DriveByCtor(task, target, nullptr, 100.0f, 90, 4, rhs);
        void* intel = *(void**)((uint8_t*)members[k] + 0x440);
        if(!intel) continue;
        AddTaskPrimaryMaybeInGroup(intel, task, false);
        ++sent;
    }
    snprintf(msg, sizeof(msg), "Drive-by! %d atirando em %s a %d m.", sent, isVeh ? "CARRO" : "PEDESTRE", (int)dist);
    Say(msg);
  #endif
#endif
}

extern "C" void OnModLoad()
{
    void* h = aml->GetLibHandle("libGTASA.so");
    if(!h) return;

    GetPad       = (GetPad_t)aml->GetSym(h, "_ZN4CPad6GetPadEi");
    HornJustDown = (HornJustDown_t)aml->GetSym(h, "_ZN4CPad12HornJustDownEv");
    IsAlive      = (IsAlive_t)aml->GetSym(h, "_ZNK4CPed7IsAliveEv");
    SetHelpMessage = (Help_t)aml->GetSym(h, "_ZN4CHud14SetHelpMessageEPKcPtbbbj");
    g_timeMs     = (uint32_t*)aml->GetSym(h, "_ZN6CTimer22m_snTimeInMillisecondsE");
    void* pc     = (void*)aml->GetSym(h, "_ZN10CPlayerPed14ProcessControlEv");
#if STAGE >= 2
    g_pedPool    = (uint8_t**)aml->GetSym(h, "_ZN6CPools11ms_pPedPoolE");
    g_vehPool    = (uint8_t**)aml->GetSym(h, "_ZN6CPools15ms_pVehiclePoolE");
    if(!g_pedPool || !g_vehPool) return;
#endif
#if STAGE >= 3
    TaskNew      = (TaskNew_t)aml->GetSym(h, "_ZN5CTasknwEj");
    DriveByCtor  = (DriveByCtor_t)aml->GetSym(h, "_ZN22CTaskSimpleGangDriveByC1EP7CEntityPK7CVectorfaab");
    AddTaskPrimaryMaybeInGroup = (AddTask_t)aml->GetSym(h, "_ZN16CPedIntelligence26AddTaskPrimaryMaybeInGroupEP5CTaskb");
    if(!TaskNew || !DriveByCtor || !AddTaskPrimaryMaybeInGroup) return;
#endif
    if(!GetPad || !HornJustDown || !IsAlive || !SetHelpMessage || !g_timeMs || !pc) return;

    HOOKSYM(PlayerPed_ProcessControl, h, "_ZN10CPlayerPed14ProcessControlEv");
}
