#include "boot_handoff.hpp"

#include <cstdint>
#include <cstdio>
#include <vector>

int main() {
    // The vector is intentionally not synchronized. The handoff owns the
    // synchronization and only the thread running the guest can change it.
    std::vector<int> order;
    uint32_t a_starts = 0, b_starts = 0;
    {
        qilin::BootHandoff handoff;
        if (!handoff.switch_to(1, 2, [&] {
                ++a_starts;
                order.push_back(2);
                int local = 123;
                handoff.switch_to(2, 3, [&] {
                    ++b_starts;
                    order.push_back(3);
                    handoff.switch_to(3, 2, [&] { ++a_starts; });
                });
                order.push_back(local);
                handoff.switch_to(2, 1, [] {});
            })) return 1;
        order.push_back(1);
        if (handoff.switch_to(1, 4, [] {}) || handoff.switch_to(1, 4, [] {})) {
            std::fprintf(stderr, "A finished worker remained eligible for a handoff.\n");
            return 1;
        }
        // Destruction wakes and joins the two parked workers.
    }
    if (order != std::vector{2, 3, 123, 1} || a_starts != 1 || b_starts != 1) {
        std::fprintf(stderr, "Guest handoff lost a parked stack or started a worker twice.\n");
        return 1;
    }
    return 0;
}
