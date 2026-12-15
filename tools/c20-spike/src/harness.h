// C2.0 spike: guest memory and the Dynarmic reference run.
#pragma once

#include "spike.h"

namespace Dynarmic::A64 { class Jit; }

namespace C20 {

class DynarmicRunner {
public:
    explicit DynarmicRunner(GuestMemory& mem);
    ~DynarmicRunner();
    // Runs from st.pc until the guest executes SVC. Returns an error text, empty on success.
    std::string Run(GuestState& st);
    void ClearCache();
    Dynarmic::A64::Jit& Load(const GuestState& st);
    void Save(GuestState& st) const;
    bool RunSlice();

private:
    struct Impl;
    std::unique_ptr<Impl> impl;
};

}  // namespace C20
