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

AccessResult MMU::access(int pid, std::int64_t reference_index, std::int64_t tick) {
    const auto found = tables_.find(pid);
    if (found == tables_.end()) throw std::invalid_argument("El PID no tiene tabla de paginas.");

    auto& table = found->second;
    if (reference_index < 0 || std::cmp_greater_equal(reference_index, table.references.size()))
        throw std::out_of_range("Indice de referencia fuera de rango.");

    const auto page = table.references[static_cast<std::size_t>(reference_index)];
    auto& entry = table.pages[page];
    if (entry.present()) {
        entry.last_access_tick = tick;
        return {AccessOutcome::Hit, page, entry.frame, std::nullopt};
    }

    std::size_t resident_count = 0;
    std::optional<std::size_t> free_frame;
    std::optional<std::size_t> victim_frame;
    std::int64_t oldest_tick = 0;
    for (std::size_t index = 0; index < frames_.size(); ++index) {
        const auto& occupant = frames_[index].occupant;
        if (!occupant) {
            if (!free_frame) free_frame = index;
        } else if (occupant->pid == pid) {
            ++resident_count;
            const auto& resident = table.pages[occupant->page];
            const auto age = policy_ == ReplacementPolicy::FIFO
                ? *resident.load_tick : *resident.last_access_tick;
            // El orden ascendente conserva el marco de menor índice si hay empate.
            if (!victim_frame || age < oldest_tick) {
                victim_frame = index;
                oldest_tick = age;
            }
        }
    }

    auto frame = free_frame;
    std::optional<std::size_t> victim_page;
    if (resident_count == max_frames_per_process || !free_frame) {
        // El enunciado omite la RAM llena bajo la cuota. Se reemplaza localmente
        // si hay un marco propio. Sin marcos propios, el motor deberá reintentar.
        if (!victim_frame)
            return {AccessOutcome::Deferred, page, std::nullopt, std::nullopt};
        frame = victim_frame;
        victim_page = frames_[*frame].occupant->page;
        table.pages[*victim_page] = {};
    }

    entry = {frame, tick, tick};
    frames_[*frame].occupant = Frame::Occupant{pid, page};
    return {AccessOutcome::Fault, page, frame, victim_page};
}

bool MMU::can_access(int pid) const {
    return std::ranges::any_of(frames_, [pid](const Frame& frame) {
        return !frame.occupant || frame.occupant->pid == pid;
    });
}

void MMU::release_frames(int pid) {
    auto& table = tables_.at(pid);
    for (auto& frame : frames_) {
        if (frame.occupant && frame.occupant->pid == pid) {
            table.pages[frame.occupant->page] = {};
            frame.occupant.reset();
        }
    }
}

const PageTable* MMU::page_table(int pid) const {
    const auto found = tables_.find(pid);
    return found == tables_.end() ? nullptr : &found->second;
}
} // namespace sim
