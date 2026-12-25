// Stand-in for the Defold SDK: the java machine of the test instead of the app's
#pragma once
#include <jni.h>
#include <string>

extern JavaVM* g_Jvm;

namespace dmAndroid
{
    class ThreadAttacher
    {
    public:
        ThreadAttacher() : m_Env(0), m_IsAttached(false)
        {
            if (g_Jvm->GetEnv((void**)&m_Env, JNI_VERSION_1_6) != JNI_OK)
            {
                m_IsAttached = g_Jvm->AttachCurrentThread((void**)&m_Env, 0) == JNI_OK;
            }
        }
        ~ThreadAttacher() { if (m_IsAttached) g_Jvm->DetachCurrentThread(); }
        JNIEnv* GetEnv() { return m_Env; }

    private:
        JNIEnv* m_Env;
        bool    m_IsAttached;
    };

    inline jclass LoadClass(JNIEnv* env, const char* name)
    {
        std::string path(name);
        for (size_t i = 0; i < path.size(); ++i)
            if (path[i] == '.') path[i] = '/';
        return env->FindClass(path.c_str());
    }
}
