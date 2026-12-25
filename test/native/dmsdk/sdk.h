// Minimal stand-in for the Defold SDK: just enough of dmsdk to compile and run
// the shared C++ layer of the extension (http2.cpp, http2_queue.cpp) on a desktop
// against plain Lua 5.1. Not a general purpose stub.

#ifndef HTTP2_TEST_DMSDK_H
#define HTTP2_TEST_DMSDK_H

#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <atomic>
#include <chrono>
#include <functional>
#include <mutex>
#include <string>

#include <lua.hpp>

#ifndef luaL_reg
#define luaL_reg luaL_Reg
#endif

// ---- logging
void TestLog(const char* level, const char* format, ...);
#define dmLogInfo(...) TestLog("INFO", __VA_ARGS__)
#define dmLogWarning(...) TestLog("WARNING", __VA_ARGS__)
#define dmLogError(...) TestLog("ERROR", __VA_ARGS__)

// ---- dmArray
template <typename T>
class dmArray
{
public:
    dmArray() : m_Data(0), m_Size(0), m_Capacity(0) {}
    ~dmArray() { free(m_Data); }

    uint32_t Size() const { return m_Size; }
    uint32_t Capacity() const { return m_Capacity; }
    uint32_t Remaining() const { return m_Capacity - m_Size; }
    bool Full() const { return m_Size == m_Capacity; }
    bool Empty() const { return m_Size == 0; }
    T* Begin() { return m_Data; }
    const T* Begin() const { return m_Data; }
    T& operator[](uint32_t i) { assert(i < m_Size); return m_Data[i]; }

    void SetCapacity(uint32_t capacity)
    {
        assert(capacity >= m_Size);
        m_Data = (T*)realloc(m_Data, sizeof(T) * (capacity ? capacity : 1));
        m_Capacity = capacity;
    }
    void OffsetCapacity(int32_t offset) { SetCapacity(m_Capacity + offset); }
    void SetSize(uint32_t size) { assert(size <= m_Capacity); m_Size = size; }
    void Push(const T& value) { assert(!Full()); m_Data[m_Size++] = value; }
    void PushArray(const T* values, uint32_t count)
    {
        assert(Remaining() >= count);
        memcpy(m_Data + m_Size, values, sizeof(T) * count);
        m_Size += count;
    }
    T& EraseSwap(uint32_t i)
    {
        assert(i < m_Size);
        m_Data[i] = m_Data[m_Size - 1];
        --m_Size;
        return m_Data[i];
    }
    void Swap(dmArray<T>& other)
    {
        T* d = m_Data; uint32_t s = m_Size; uint32_t c = m_Capacity;
        m_Data = other.m_Data; m_Size = other.m_Size; m_Capacity = other.m_Capacity;
        other.m_Data = d; other.m_Size = s; other.m_Capacity = c;
    }

private:
    dmArray(const dmArray&);
    dmArray& operator=(const dmArray&);

    T*       m_Data;
    uint32_t m_Size;
    uint32_t m_Capacity;
};

// ---- dmMutex
namespace dmMutex
{
    typedef std::mutex* HMutex;
    inline HMutex New() { return new std::mutex(); }
}
#define DM_MUTEX_SCOPED_LOCK(_m_) std::lock_guard<std::mutex> _dm_scoped_lock(*(_m_))

// ---- dmTime
namespace dmTime
{
    extern std::atomic<uint64_t> g_Offset; // test.advance(ms)
    inline uint64_t GetMonotonicTime()
    {
        return (uint64_t)std::chrono::duration_cast<std::chrono::microseconds>(
            std::chrono::steady_clock::now().time_since_epoch()).count() + g_Offset;
    }
    inline uint64_t GetTime() { return GetMonotonicTime(); }
}

// ---- hashes
typedef uint64_t dmhash_t;
inline dmhash_t dmHashString64(const char* text) { return (dmhash_t)std::hash<std::string>()(text); }

// ---- config
struct ConfigFile;
typedef ConfigFile* HConfigFile;
int32_t ConfigFileGetInt(HConfigFile config, const char* key, int32_t default_value);
float ConfigFileGetFloat(HConfigFile config, const char* key, float default_value);

// ---- extension
// Defold 1.14.2 by default: the three-argument declaration with a register
// callback and one generic event callback. HTTP2_TEST_LEGACY stands for
// 1.12.4-1.14.1: the eight-argument declaration and ExtensionEvent
typedef enum ExtensionResult { EXTENSION_RESULT_OK = 0 } ExtensionResult;
struct ExtensionAppParams { HConfigFile m_ConfigFile; };
struct ExtensionParams { HConfigFile m_ConfigFile; void* m_ResourceFactory; lua_State* m_L; };

#if defined(HTTP2_TEST_LEGACY)

typedef enum ExtensionEventID
{
    EXTENSION_EVENT_ID_ACTIVATEAPP,
    EXTENSION_EVENT_ID_DEACTIVATEAPP,
    EXTENSION_EVENT_ID_ICONIFYAPP,
    EXTENSION_EVENT_ID_DEICONIFYAPP,
    EXTENSION_EVENT_ID_ENGINE_INITIALIZED,
    EXTENSION_EVENT_ID_ENGINE_DELETE,
} ExtensionEventID;
struct ExtensionEvent { ExtensionEventID m_Event; };

struct TestExtension
{
    ExtensionResult (*m_AppInitialize)(ExtensionAppParams*);
    ExtensionResult (*m_AppFinalize)(ExtensionAppParams*);
    ExtensionResult (*m_Initialize)(ExtensionParams*);
    ExtensionResult (*m_Update)(ExtensionParams*);
    void (*m_OnEvent)(ExtensionParams*, const ExtensionEvent*);
    ExtensionResult (*m_Finalize)(ExtensionParams*);
};
extern TestExtension g_TestExtension;

#define DM_DECLARE_EXTENSION(symbol, name, app_init, app_final, init, update, on_event, final) \
    TestExtension g_TestExtension = { app_init, app_final, init, update, on_event, final };

#else

struct TestExtension
{
    ExtensionResult (*m_AppInitialize)(ExtensionAppParams*);
    ExtensionResult (*m_AppFinalize)(ExtensionAppParams*);
    ExtensionResult (*m_Initialize)(ExtensionParams*);
    ExtensionResult (*m_Update)(ExtensionParams*);
    void (*m_OnEvent)(ExtensionParams*, dmhash_t, const void*, uint32_t);
    ExtensionResult (*m_Finalize)(ExtensionParams*);
};
typedef TestExtension* HExtension;

inline void ExtensionSetAppInitializeFn(HExtension e, ExtensionResult (*fn)(ExtensionAppParams*)) { e->m_AppInitialize = fn; }
inline void ExtensionSetAppFinalizeFn(HExtension e, ExtensionResult (*fn)(ExtensionAppParams*)) { e->m_AppFinalize = fn; }
inline void ExtensionSetInitializeFn(HExtension e, ExtensionResult (*fn)(ExtensionParams*)) { e->m_Initialize = fn; }
inline void ExtensionSetFinalizeFn(HExtension e, ExtensionResult (*fn)(ExtensionParams*)) { e->m_Finalize = fn; }
inline void ExtensionSetUpdateFn(HExtension e, ExtensionResult (*fn)(ExtensionParams*)) { e->m_Update = fn; }
inline void ExtensionSetEventFn(HExtension e, void (*fn)(ExtensionParams*, dmhash_t, const void*, uint32_t)) { e->m_OnEvent = fn; }

struct TestExtensionDesc
{
    ExtensionResult (*m_Register)(HExtension);
    ExtensionResult (*m_Unregister)(HExtension);
};
extern TestExtensionDesc g_TestExtensionDesc;

// The test registers the extension on every initialize, as the engine does on
// every start, and drives it through g_TestExtension
#define DM_DECLARE_EXTENSION_3(name, register_fn, unregister_fn) \
    TestExtensionDesc g_TestExtensionDesc = { register_fn, unregister_fn };
#define DM_DECLARE_EXTENSION(name, register_fn, unregister_fn) DM_DECLARE_EXTENSION_3(name, register_fn, unregister_fn)

#endif

// ---- dmScript
namespace dmScript
{
    struct LuaCallbackInfo
    {
        lua_State* m_L;
        int        m_FunctionRef;
        int        m_SelfRef;
        bool       m_IsValid;
    };

    extern std::atomic<int> g_LiveCallbacks;

    // The test invalidates callbacks to simulate a deleted script instance
    LuaCallbackInfo* CreateCallback(lua_State* L, int index);
    bool IsCallbackValid(LuaCallbackInfo* callback);
    lua_State* GetCallbackLuaContext(LuaCallbackInfo* callback);
    void GetInstance(lua_State* L);
    void SetInstance(lua_State* L);
    bool SetupCallback(LuaCallbackInfo* callback);
    void TeardownCallback(LuaCallbackInfo* callback);
    void DestroyCallback(LuaCallbackInfo* callback);
    void PushHash(lua_State* L, dmhash_t hash);
    int PCall(lua_State* L, int nargs, int nresult);
}

#endif // HTTP2_TEST_DMSDK_H
