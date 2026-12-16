// Stand-in for dmsdk/engine/engine_event.h of Defold 1.14.2: the state and
// window events with the hashes and values of the engine.

#ifndef HTTP2_TEST_DMSDK_ENGINE_EVENT_H
#define HTTP2_TEST_DMSDK_ENGINE_EVENT_H

#include <dmsdk/sdk.h>

#define ENGINE_STATE_EVENT ((dmhash_t)0xd92614b3c5b3e228ULL)
#define ENGINE_WINDOW_EVENT ((dmhash_t)0xb21cd20030d03b2fULL)

typedef enum EngineState
{
    ENGINE_STATE_INITIALIZED  = 4,
    ENGINE_STATE_DELETE_BEGIN = 5,
} EngineState;

typedef struct EngineStateEvent
{
    enum EngineState m_State;
} EngineStateEvent;

typedef enum EngineWindowEventType
{
    ENGINE_WINDOW_EVENT_RESIZED      = 0,
    ENGINE_WINDOW_EVENT_MINIMIZED    = 1,
    ENGINE_WINDOW_EVENT_RESTORED     = 2,
    ENGINE_WINDOW_EVENT_FOCUS_GAINED = 3,
    ENGINE_WINDOW_EVENT_FOCUS_LOST   = 4,
} EngineWindowEventType;

typedef struct EngineWindowEvent
{
    void*                      m_Window;
    enum EngineWindowEventType m_Type;
    union
    {
        struct
        {
            uint32_t m_Width;
            uint32_t m_Height;
        } m_Resized;
    } m_Data;
} EngineWindowEvent;

#endif // HTTP2_TEST_DMSDK_ENGINE_EVENT_H
