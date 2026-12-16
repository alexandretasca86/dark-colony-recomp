// Emulated COM objects: the guest gets [vtable][id] in its own memory; the host keeps the object.
#pragma once

#include "guest-runtime.h"

#include <initializer_list>
#include <mutex>
#include <string>
#include <utility>
#include <vector>

namespace guest {

struct HostObject {
    virtual ~HostObject() = default;
    uint32_t refs = 1;
    uint32_t guestThis = 0;
};

// Address of a thunk that stops execution and reports the name (unimplemented method).
uint32_t UnimplementedAddress(const std::string& name);

// Builds a vtable in guest space. Methods with a null fn become traps that report the given name.
struct Method {
    const char* name;
    HostFn fn;
};
uint32_t BuildVtable(const char* iface, std::initializer_list<Method> methods);

uint32_t WrapObject(HostObject* object, uint32_t vtable);
HostObject* LookupObject(uint32_t guestThis);
template <class T> T* Unwrap(uint32_t guestThis) { return dynamic_cast<T*>(LookupObject(guestThis)); }

// Generic AddRef/Release.
void ComAddRef(Cpu& c);
void ComRelease(Cpu& c);

} // namespace guest
