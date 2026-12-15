#include "names_lib.h"
LibThing::LibThing() : Value(77) {}
int LibThing::Get() const { return Value + 1; }
int LibThing::Virtual() const { return Value + 2; }
int LibFree(int x) { return x * 100; }
int LibHidden(int x) { return x * 1000; }
