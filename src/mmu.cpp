#include "mmu.hpp"

#include <algorithm>
#include <stdexcept>
#include <utility>

namespace sim {
void MMU::register_process(int pid, std::int64_t size_kb, std::int64_t burst,
                           std::optional<std::span<const std::size_t>> references) {
    if (pid <= 0) throw std::invalid_argument("El PID debe ser positivo.");
    if (size_kb <= 0) throw std::invalid_argument("El tamaño debe ser positivo.");
    if (burst <= 0) throw std::invalid_argument("La rafaga debe ser positiva.");
    if (tables_.contains(pid)) throw std::invalid_argument("El PID ya tiene tabla de paginas.");

    // Redondear hacia arriba sin sumar al tamaño, que puede estar cerca del máximo.
    const auto page_count = size_kb / page_kb + (size_kb % page_kb != 0);
    PageTable table{size_kb, {}, {}};
    if (std::cmp_greater(page_count, table.pages.max_size()) ||
        std::cmp_greater(burst, table.references.max_size()))
        throw std::length_error("La tabla o la secuencia de referencias es demasiado grande.");

    const auto pages = static_cast<std::size_t>(page_count);
    const auto length = static_cast<std::size_t>(burst);
    if (references && (references->size() != length ||
        std::ranges::any_of(*references, [pages](std::size_t page) { return page >= pages; })))
        throw std::invalid_argument("La secuencia no coincide con la rafaga o contiene paginas invalidas.");

    table.pages.resize(pages);
    if (references) {
        table.references.assign(references->begin(), references->end());
    } else {
        table.references.resize(length);
        std::uniform_int_distribution<std::size_t> page(0, pages - 1);
        for (auto& reference : table.references) reference = page(random_);
    }
    tables_.emplace(pid, std::move(table));
}

const PageTable* MMU::page_table(int pid) const {
    const auto found = tables_.find(pid);
    return found == tables_.end() ? nullptr : &found->second;
}
} // namespace sim
