// A class whose code lives in another DLL, as engine classes do for the game module.
#pragma once
#ifdef NAMES_LIB
#define LIB_API __declspec(dllexport)
#else
#define LIB_API __declspec(dllimport)
#endif

class LIB_API LibThing
{
  public:
    LibThing();
    int Get() const;
    virtual int Virtual() const;
    int Value;
};
LIB_API int LibFree(int x);
