#include "queryguard.h"

#include "log.h"

#define WIN32_LEAN_AND_MEAN
#include <windows.h>

#include <d3d9.h>

#include <cstdint>

namespace {

// The two callbacks of a query for a lost device and a reset (see queryguard.h). `this` is a small object of its own
// ({vtable, the query object}, made at 0x590D00), not the query object.
constexpr uint32_t kLostSlot = 0x010DA974, kLostFn = 0x00590CA0;
constexpr uint32_t kResetSlot = 0x010DA978, kResetFn = 0x00590CC0;
constexpr uint32_t kQueryObject = 4;  // from the callbacks' `this`: the query object
constexpr uint32_t kQueryAt = 0x10;   // in the query object: its IDirect3DQuery9

struct StandIn : IDirect3DQuery9 {
    HRESULT WINAPI QueryInterface(REFIID, void** out) override {
        if (out) *out = nullptr;
        return E_NOINTERFACE;
    }
    ULONG WINAPI AddRef() override { return 1; }
    ULONG WINAPI Release() override { return 1; }  // the game releases it as it would its own
    HRESULT WINAPI GetDevice(IDirect3DDevice9** out) override {
        if (out) *out = nullptr;
        return D3DERR_DEVICELOST;
    }
    D3DQUERYTYPE WINAPI GetType() override { return D3DQUERYTYPE_OCCLUSION; }
    DWORD WINAPI GetDataSize() override { return sizeof(DWORD); }
    HRESULT WINAPI Issue(DWORD) override { return D3D_OK; }
    HRESULT WINAPI GetData(void*, DWORD, DWORD) override { return D3DERR_DEVICELOST; }
};
StandIn g_stand_in;

IDirect3DQuery9** query_of(void* self) {
    uint8_t* object = *reinterpret_cast<uint8_t**>(static_cast<uint8_t*>(self) + kQueryObject);
    return reinterpret_cast<IDirect3DQuery9**>(object + kQueryAt);
}

void __fastcall hk_lost(void* self, void*) {
    IDirect3DQuery9** q = query_of(self);
    if (*q) (*q)->Release();
    *q = &g_stand_in;
}

using ResetFn = HRESULT(__thiscall*)(void*);
HRESULT __fastcall hk_reset(void* self, void*) {
    IDirect3DQuery9** q = query_of(self);
    *q = nullptr;
    const HRESULT hr = reinterpret_cast<ResetFn>(static_cast<uintptr_t>(kResetFn))(self);
    if (!*q) {
        *q = &g_stand_in;
        static LONG told = 0;
        if (InterlockedIncrement(&told) <= 2) {
            LOG_INFO("Visibility queries: one could not be made again after a device reset (0x%08X): the lens flare or the "
                     "scene's brightness goes without a count until the next reset", static_cast<unsigned>(hr));
        }
    }
    return hr;
}

bool swap_slot(uint32_t slot, uint32_t expect, const void* fn) {
    auto* p = reinterpret_cast<uint32_t*>(static_cast<uintptr_t>(slot));
    DWORD old = 0;
    if (*p != expect || !VirtualProtect(p, 4, PAGE_READWRITE, &old)) return false;
    *p = static_cast<uint32_t>(reinterpret_cast<uintptr_t>(fn));
    DWORD ignored = 0;
    VirtualProtect(p, 4, old, &ignored);
    return true;
}

bool slots_match() {
    __try {
        return *reinterpret_cast<uint32_t*>(static_cast<uintptr_t>(kLostSlot)) == kLostFn &&
               *reinterpret_cast<uint32_t*>(static_cast<uintptr_t>(kResetSlot)) == kResetFn;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

}  // namespace

bool queryguard_install() {
    // The reset's half first: a stand-in is only ever left where the reset puts a real query back over it.
    if (!slots_match() || !swap_slot(kResetSlot, kResetFn, reinterpret_cast<const void*>(&hk_reset)) ||
        !swap_slot(kLostSlot, kLostFn, reinterpret_cast<const void*>(&hk_lost))) {
        LOG_ERROR("Visibility queries: the game's own handling of a lost device did not match this build; left as it is");
        return false;
    }
    LOG_INFO("Visibility queries: a stand-in answers while the display device is lost (the game asked an empty place)");
    return true;
}
