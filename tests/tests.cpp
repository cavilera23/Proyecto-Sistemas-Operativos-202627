#include "cli.hpp"
#include "mmu.hpp"

#include <algorithm>
#include <chrono>
#include <iostream>
#include <limits>
#include <sstream>
#include <stdexcept>
#include <thread>
#include <vector>

namespace {
void require(bool condition, const char* message) {
    if (!condition) throw std::runtime_error(message);
}

std::vector<int> execution(const sim::Model& model) {
    std::vector<int> result;
    for (const auto& segment : model.history())
        for (auto tick = segment.begin; tick < segment.end; ++tick) result.push_back(segment.pid);
    return result;
}

void invariant(const sim::Model& model) {
    int running = 0;
    sim::Tick consumed = 0;
    for (const auto& [pid, pcb] : model.processes()) {
        require(pid == pcb.pid && pcb.remaining >= 0 && pcb.remaining <= pcb.burst, "PCB corrupto");
        running += pcb.state == sim::State::Running;
        consumed += pcb.burst - pcb.remaining;
        require((pcb.state == sim::State::Terminated) == (pcb.remaining == 0), "Finalizacion invalida");
        if (pcb.completion) {
            require(pcb.first_run.has_value(), "Finalizado sin primera ejecucion");
            require(*pcb.completion - pcb.arrival == pcb.waiting + pcb.burst, "WT/TAT incorrectos");
        }
    }
    require(running <= 1, "Dos procesos ejecutando a la vez");
    require(consumed == model.busy_ticks(), "Tiempo CPU inconsistente");
}

void mmu_registration() {
    sim::MMU mmu;
    require(sim::MMU::ram_kb == 64 && sim::MMU::page_kb == 8 &&
            mmu.frames().size() == 8 && sim::MMU::max_frames_per_process == 3,
            "Geometria de RAM incorrecta");
    for (const auto& frame : mmu.frames())
        require(!frame.occupant, "Marco ocupado al iniciar");

    const std::array<std::int64_t, 6> sizes{1, 8, 9, 32, 64, 65};
    const std::array<std::size_t, 6> page_counts{1, 1, 2, 4, 8, 9};
    for (std::size_t i = 0; i < sizes.size(); ++i) {
        const int pid = static_cast<int>(i) + 1;
        mmu.register_process(pid, sizes[i], 5);
        const auto* table = mmu.page_table(pid);
        require(table && table->size_kb == sizes[i] && table->pages.size() == page_counts[i],
                "Redondeo de paginas incorrecto");
        require(table->references.size() == 5, "Longitud de referencias incorrecta");
        for (auto page : table->references)
            require(page < table->pages.size(), "Referencia fuera de rango");
        for (const auto& entry : table->pages)
            require(!entry.present() && !entry.load_tick && !entry.last_access_tick,
                    "Pagina presente o con ticks al registrar");
    }

    const std::vector<std::size_t> references{0, 1, 2, 0, 3};
    mmu.register_process(7, 32, 5, references);
    require(mmu.page_table(7) && mmu.page_table(7)->references == references,
            "No se conservo la secuencia controlada");

    const auto rejects = [&](int pid, auto size_kb, auto burst,
                             std::optional<std::span<const std::size_t>> sequence = std::nullopt) {
        try {
            mmu.register_process(pid, size_kb, burst, sequence);
            require(false, "Registro de memoria invalido aceptado");
        } catch (const std::invalid_argument&) {
        } catch (const std::length_error&) {
        }
    };
    rejects(0, 8, 5);
    rejects(8, 0, 5);
    rejects(8, 8, -1);
    rejects(7, 8, 1);
    rejects(8, 32, 4, references);
    rejects(8, 24, 5, references);
    rejects(8, 32, 5, std::span<const std::size_t>{});
    rejects(8, std::numeric_limits<std::int64_t>::max(), 1);
    rejects(8, 8, std::numeric_limits<std::int64_t>::max());
    require(!mmu.page_table(0) && !mmu.page_table(8), "El registro invalido dejo una tabla");
    require(mmu.page_table(7)->references == references, "El PID duplicado altero la tabla");
    for (const auto& frame : mmu.frames())
        require(!frame.occupant, "El registro asigno un marco");
}

void check_mmu_mappings(const sim::MMU& mmu, int pid) {
    const auto& pages = mmu.page_table(pid)->pages;
    std::size_t residents = 0;
    for (std::size_t page = 0; page < pages.size(); ++page) {
        const auto& entry = pages[page];
        if (entry.present()) {
            const auto& occupant = mmu.frames().at(*entry.frame).occupant;
            require(occupant && occupant->pid == pid && occupant->page == page,
                    "Tabla incongruente con la RAM");
            require(entry.load_tick && entry.last_access_tick, "Pagina residente sin ticks");
            ++residents;
        } else {
            require(!entry.load_tick && !entry.last_access_tick, "Pagina ausente con ticks");
        }
    }
    std::size_t owned = 0;
    for (const auto& frame : mmu.frames())
        if (frame.occupant && frame.occupant->pid == pid) ++owned;
    require(residents == owned && residents <= sim::MMU::max_frames_per_process,
            "Marcos sin mapear o cuota superada");
}

void mmu_replacement(sim::ReplacementPolicy initial, sim::ReplacementPolicy final,
                     std::size_t expected_victim, bool tied_ticks = false) {
    using sim::AccessOutcome;
    using sim::ReplacementPolicy;
    sim::MMU mmu;
    require(mmu.replacement_policy() == ReplacementPolicy::FIFO, "Politica inicial incorrecta");
    mmu.set_replacement_policy(initial);
    mmu.register_process(1, 32, 5, std::array<std::size_t, 5>{0, 1, 2, 0, 3});

    int hits = 0, faults = 0, replacements = 0;
    for (std::int64_t index = 0; index < 5; ++index) {
        if (index == 4) mmu.set_replacement_policy(final);
        const auto result = mmu.access(1, index, tied_ticks ? 0 : index);
        const auto& entry = mmu.page_table(1)->pages[result.page];
        hits += result.outcome == AccessOutcome::Hit;
        faults += result.outcome == AccessOutcome::Fault;
        replacements += result.victim_page.has_value();
        if (index < 3) {
            require(result.outcome == AccessOutcome::Fault && result.page == static_cast<std::size_t>(index) &&
                    result.frame == result.page && !result.victim_page, "Primer marco FREE incorrecto");
            const auto tick = tied_ticks ? 0 : index;
            require(entry.load_tick == tick && entry.last_access_tick == tick, "Ticks de carga incorrectos");
        } else if (index == 3) {
            require(result.outcome == AccessOutcome::Hit && result.page == 0 && result.frame == 0 &&
                    !result.victim_page, "Hit incorrecto");
            require(entry.load_tick == 0 && entry.last_access_tick == (tied_ticks ? 0 : 3),
                    "El hit no conservo la carga o actualizo el ultimo acceso");
        } else {
            require(result.outcome == AccessOutcome::Fault && result.page == 3 &&
                    result.victim_page == expected_victim && result.frame == expected_victim,
                    "Victima o marco reutilizado incorrecto");
            require(!mmu.page_table(1)->pages[expected_victim].present(), "Victima aun presente");
            const auto tick = tied_ticks ? 0 : index;
            require(entry.load_tick == tick && entry.last_access_tick == tick,
                    "Ticks de reemplazo incorrectos");
        }
        check_mmu_mappings(mmu, 1);
    }
    require(mmu.replacement_policy() == final, "Cambio de politica incorrecto");
    require(hits == 1 && faults == 4 && hits + faults == 5 &&
            replacements == 1 && replacements <= faults, "Totales de prueba incorrectos");
    require(!mmu.frames()[3].occupant, "La cuota no se aplico cuando habia marcos libres");
}

void mmu_saturation(std::int64_t own_frames) {
    using sim::AccessOutcome;
    sim::MMU mmu;
    const std::array<std::size_t, 3> pages{0, 1, 2};
    mmu.register_process(1, 24, 3, pages);
    mmu.register_process(2, 24, 3, pages);
    mmu.register_process(3, 24, 3, pages);
    mmu.register_process(4, 16, 2, std::array<std::size_t, 2>{0, 1});
    mmu.register_process(5, 8, 1, std::array<std::size_t, 1>{0});

    std::int64_t tick = 0;
    for (int pid : {1, 2})
        for (std::int64_t index = 0; index < 3; ++index) mmu.access(pid, index, tick++);
    for (std::int64_t index = 0; index < own_frames; ++index) mmu.access(3, index, tick++);
    for (std::int64_t index = 0; index < 2 - own_frames; ++index) mmu.access(4, index, tick++);

    const auto before = mmu.frames();
    for (const auto& frame : before) require(frame.occupant.has_value(), "La RAM no se lleno");
    for (int attempt = 0; attempt < 2; ++attempt) {
        const auto deferred = mmu.access(5, 0, tick++);
        require(deferred.outcome == AccessOutcome::Deferred && deferred.page == 0 &&
                !deferred.frame && !deferred.victim_page, "Acceso sin marcos propios no aplazado");
    }
    for (std::size_t index = 0; index < before.size(); ++index) {
        const auto& occupant = mmu.frames()[index].occupant;
        require(occupant && occupant->pid == before[index].occupant->pid &&
                occupant->page == before[index].occupant->page, "El aplazamiento altero la RAM");
    }
    require(!mmu.page_table(5)->pages[0].present(), "El aplazamiento cargo una pagina");

    const auto result = mmu.access(3, own_frames, tick);
    require(result.outcome == AccessOutcome::Fault && result.victim_page == 0 && result.frame == 6,
            "Reemplazo anticipado incorrecto");
    for (std::size_t index = 0; index < before.size(); ++index) {
        const auto& occupant = mmu.frames()[index].occupant;
        const auto expected = index == 6 ? result.page : before[index].occupant->page;
        require(occupant && occupant->pid == before[index].occupant->pid &&
                occupant->page == expected, "El reemplazo no fue local");
    }
    for (int pid = 1; pid <= 5; ++pid) check_mmu_mappings(mmu, pid);
}

void mmu_invalid_access() {
    sim::MMU mmu;
    mmu.register_process(1, 8, 1, std::array<std::size_t, 1>{0});
    for (int pid : {0, -1, 2}) {
        try {
            mmu.access(pid, 0, 0);
            require(false, "PID inexistente aceptado");
        } catch (const std::invalid_argument&) {}
    }
    for (int index : {-1, 1}) {
        try {
            mmu.access(1, index, 0);
            require(false, "Indice invalido aceptado");
        } catch (const std::out_of_range&) {}
    }
    for (const auto& frame : mmu.frames())
        require(!frame.occupant, "Un acceso invalido modifico la RAM");
    check_mmu_mappings(mmu, 1);
}

void model_memory() {
    sim::Model model;
    try {
        model.create("Invalido", 5, 0);
        require(false, "Alta sin memoria valida aceptada");
    } catch (const std::invalid_argument&) {}
    require(model.processes().empty() && !model.mmu().page_table(1), "Alta parcial");
    require(model.create("A", 4, 8) == 1 && model.create("B", 3, 8) == 2,
            "El alta invalida consumio un PID");

    const auto& events = model.memory_events();
    require(events.empty(), "Historial de memoria antes del primer tick");
    const auto& page_a = model.mmu().page_table(1)->pages[0];
    const auto& page_b = model.mmu().page_table(2)->pages[0];
    model.resume();
    require(!page_a.present() && !page_b.present(), "El despacho cargo una pagina");
    model.step();
    require(page_a.frame == 0 && page_a.load_tick == 1 && page_a.last_access_tick == 1 &&
            model.processes().at(1).remaining == 3, "Primer acceso fuera de tick");
    model.pause();
    require(page_a.last_access_tick == 1 && !page_b.present() && model.clock() == 1 &&
            events.size() == 1,
            "La pausa consumio una referencia");
    model.resume();
    model.step();
    require(model.processes().at(1).state == sim::State::Ready && page_a.frame == 0 &&
            page_a.last_access_tick == 2 && !page_b.present(), "RR perdio marcos o adelanto un acceso");
    model.step();
    require(page_a.frame == 0 && page_a.last_access_tick == 2 && page_b.last_access_tick == 3,
            "Acceso en tick ajeno");

    model.set_replacement_policy(sim::ReplacementPolicy::LRU);
    require(page_a.frame == 0 && page_b.frame == 1 && page_a.load_tick == 1,
            "El cambio de reemplazo reinicio la memoria");

    for (int tick = 0; tick < 3; ++tick) model.step();
    require(model.processes().at(1).state == sim::State::Terminated &&
            !page_a.present() && !model.mmu().frames()[0].occupant && page_b.present(),
            "TERMINATED no libero todos y solo sus marcos");
    require(model.mmu().page_table(1)->references.size() == 4, "Se perdio la tabla finalizada");
    model.step();
    model.step(); // IDLE
    require(model.clock() == 8 && model.busy_ticks() == 7 && !page_b.present() &&
            !model.mmu().frames()[1].occupant && model.history().back().pid == 0,
            "Liberacion final o IDLE incorrectos");
    check_mmu_mappings(model.mmu(), 1);
    check_mmu_mappings(model.mmu(), 2);
    require(events.size() == 7 && static_cast<sim::Tick>(events.size()) == model.busy_ticks(),
            "Se perdieron accesos al finalizar o se registro un IDLE");
    const auto pids = execution(model);
    for (std::size_t i = 0; i < events.size(); ++i) {
        const auto& event = events[i];
        const auto outcome = i == 0 || i == 2 ? sim::AccessOutcome::Fault : sim::AccessOutcome::Hit;
        const auto policy = i < 3 ? sim::ReplacementPolicy::FIFO : sim::ReplacementPolicy::LRU;
        require(event.tick == static_cast<sim::Tick>(i + 1) && event.pid == pids[i] &&
                event.access.page == 0 && event.access.outcome == outcome &&
                event.access.frame == static_cast<std::size_t>(event.pid - 1) &&
                !event.access.victim_page && event.policy == policy, "Evento historico incorrecto");
    }
}

void model_memory_saturation(sim::Policy policy) {
    sim::Model model;
    model.set_policy(policy, 1);
    for (int i = 0; i < 8; ++i) {
        // Bajo SRTF, cada llegada desapropia a la anterior y conserva sus marcos.
        model.create("Residente", policy == sim::Policy::RR ? 2 : 20 - 2 * i, 8);
        if (policy == sim::Policy::SRTF) model.step();
    }
    const int waiting_pid = model.create("Aplazado", 1, 8);
    if (policy == sim::Policy::RR)
        for (int i = 0; i < 8; ++i) model.step();
    for (const auto& frame : model.mmu().frames())
        require(frame.occupant.has_value(), "No se alcanzo saturacion en el motor");
    const auto& waiting = model.processes().at(waiting_pid);
    const auto& page = model.mmu().page_table(waiting_pid)->pages[0];
    const sim::Tick expected_start = policy == sim::Policy::RR ? 9 : 13;
    model.resume();
    require(waiting.state == sim::State::Ready, "El despacho eligio un PID sin acceso");
    while (model.clock() < expected_start) {
        model.step();
        require(waiting.remaining == 1 && !waiting.first_run && !page.present() &&
                waiting.waiting == model.clock() - waiting.arrival,
                "El aplazamiento consumio rafaga, referencia o espera");
        require(model.busy_ticks() == model.clock(), "La saturacion genero IDLE con PID elegibles");
        invariant(model);
    }
    require(waiting.state == sim::State::Running, "No se redespacho al liberar un marco");
    model.step();
    require(waiting.first_run == expected_start && waiting.completion == expected_start + 1 &&
            waiting.waiting == expected_start - waiting.arrival &&
            model.history().back().pid == waiting_pid && !page.present(),
            "Reanudacion, tiempo de respuesta o liberacion incorrectos");
    invariant(model);
}

bool same_event(const sim::MemoryEvent& a, const sim::MemoryEvent& b) {
    return a.tick == b.tick && a.pid == b.pid && a.policy == b.policy &&
           a.access.outcome == b.access.outcome && a.access.page == b.access.page &&
           a.access.frame == b.access.frame && a.access.victim_page == b.access.victim_page;
}

bool same_page(const sim::PageTableEntry& a, const sim::PageTableEntry& b) {
    return a.frame == b.frame && a.load_tick == b.load_tick && a.last_access_tick == b.last_access_tick;
}

void official_scenario(bool fifo) {
    using sim::AccessOutcome;
    using sim::Policy;
    using sim::ReplacementPolicy;
    sim::Model model;
    const auto policy = fifo ? ReplacementPolicy::FIFO : ReplacementPolicy::LRU;
    model.set_replacement_policy(policy);
    model.set_policy(fifo ? Policy::RR : Policy::SRTF, 2);
    const std::vector<sim::WorkloadEntry> rr_workload{{"Proc_A", 5, 1, 0, 32}, {"Proc_B", 3, 2, 0, 16}};
    const std::vector<sim::WorkloadEntry> srtf_workload{{"Job_Alpha", 6, 1, 0, 40},
        {"Job_Beta", 4, 2, 1, 24}, {"Job_Gamma", 5, 1, 2, 32}};
    const auto& workload = fifo ? rr_workload : srtf_workload;
    require(model.load(workload) == workload.size(), "Carga del escenario oficial incorrecta");
    const std::vector<std::size_t> page_counts = fifo ? std::vector<std::size_t>{4, 2}
                                                    : std::vector<std::size_t>{5, 3, 4};
    for (const auto& [pid, pcb] : model.processes()) {
        const auto& table = *model.mmu().page_table(pid);
        require(pcb.arrival == workload[pid - 1].arrival && table.pages.size() == page_counts[pid - 1] &&
                table.references.size() == static_cast<std::size_t>(pcb.burst),
                "Llegada, paginas o longitud de secuencia incorrecta");
        for (auto page : table.references)
            require(page < table.pages.size(), "Referencia fuera de rango en escenario oficial");
        for (const auto& page : table.pages) require(!page.present(), "Pagina inicialmente residente");
    }
    for (const auto& frame : model.mmu().frames()) require(!frame.occupant, "RAM inicial ocupada");

    const std::vector<int> expected_pids = fifo ? std::vector<int>{1,1,2,2,1,1,2,1}
        : std::vector<int>{1,2,2,2,2,1,1,1,1,1,3,3,3,3,3};
    std::size_t hits = 0, faults = 0, replacements = 0;
    for (int pid : expected_pids) {
        const auto before = model;
        const auto& pcb = before.processes().at(pid);
        const auto& table = *before.mmu().page_table(pid);
        const auto page = table.references[pcb.burst - pcb.remaining];
        model.step();
        invariant(model);
        const auto& events = model.memory_events();
        require(events.size() == before.memory_events().size() + 1 &&
                static_cast<sim::Tick>(events.size()) == model.busy_ticks(),
                "El tick ocupado no genero exactamente un evento");
        const auto& event = events.back();
        const auto& access = event.access;
        require(event.tick == model.clock() && event.pid == pid && event.policy == policy &&
                access.page == page && access.frame, "Evento fuera de orden o referencia incorrecta");

        std::optional<std::size_t> victim;
        const auto& previous_frame = before.mmu().frames().at(*access.frame).occupant;
        if (table.pages[page].present()) {
            ++hits;
            require(access.outcome == AccessOutcome::Hit && access.frame == table.pages[page].frame,
                    "Hit o marco incorrecto");
        } else {
            ++faults;
            require(access.outcome == AccessOutcome::Fault, "Fallo no registrado");
            std::size_t residents = 0;
            for (const auto& entry : table.pages) residents += entry.present();
            if (residents == sim::MMU::max_frames_per_process) {
                ++replacements;
                for (std::size_t i = 0; i < table.pages.size(); ++i) {
                    const auto& entry = table.pages[i];
                    if (!entry.present()) continue;
                    const auto age = [&](const auto& resident) {
                        return fifo ? resident.load_tick : resident.last_access_tick;
                    };
                    if (!victim || age(entry) < age(table.pages[*victim])) victim = i;
                }
                require(previous_frame && previous_frame->pid == pid && previous_frame->page == victim &&
                        !model.mmu().page_table(pid)->pages.at(*victim).present(), "Reemplazo no local o victima incorrecta");
            } else {
                require(!previous_frame, "Un fallo bajo la cuota no uso un marco libre");
            }
        }
        require(access.victim_page == victim, "Victima registrada incorrecta");
        if (!fifo && model.clock() == 1)
            require(model.processes().at(1).state == sim::State::Ready &&
                    model.processes().at(2).state == sim::State::Running, "Job_Beta no desapropio a Job_Alpha");
        for (const auto& [owner, current] : model.processes()) {
            check_mmu_mappings(model.mmu(), owner);
            const auto& pages = model.mmu().page_table(owner)->pages;
            if (current.state == sim::State::Terminated)
                for (const auto& entry : pages) require(!entry.present(), "TERMINATED con marcos");
            if (owner != pid)
                require(std::ranges::equal(pages, before.mmu().page_table(owner)->pages, same_page),
                        "Se alteraron paginas de otro proceso");
            if (owner == pid && current.state != sim::State::Terminated)
                require(pages[page].frame == access.frame && pages[page].last_access_tick == event.tick,
                        "El acceso no quedo reflejado en RAM");
        }
        for (const auto& frame : model.mmu().frames())
            require(!frame.occupant || model.processes().contains(frame.occupant->pid), "Marco de PID desconocido");

        if (fifo && model.clock() == 3) {
            const auto frozen = model;
            model.pause();
            require(model.processes().at(2).state == sim::State::Paused, "No se pauso Proc_B en el tick 3");
            model.resume();
            require(model.clock() == 3 && model.processes().at(2).state == sim::State::Running &&
                    std::ranges::equal(model.memory_events(), frozen.memory_events(), same_event),
                    "Pausa o reanudacion altero el reloj o los eventos");
            for (const auto& [owner, current] : model.processes()) {
                check_mmu_mappings(model.mmu(), owner);
                require(std::ranges::equal(model.mmu().page_table(owner)->pages,
                                           frozen.mmu().page_table(owner)->pages, same_page),
                        "La pausa o reanudacion altero los marcos");
            }
        }
    }
    require(execution(model) == expected_pids, "Gantt del escenario oficial incorrecto");
    const std::vector<std::array<sim::Tick, 4>> metrics = fifo
        ? std::vector<std::array<sim::Tick, 4>>{{8,3,8,0}, {7,4,7,2}}
        : std::vector<std::array<sim::Tick, 4>>{{10,4,10,0}, {5,0,4,0}, {15,8,13,8}};
    for (const auto& [pid, pcb] : model.processes()) {
        require(pcb.completion && pcb.first_run, "Faltan tiempos finales");
        require(std::array{*pcb.completion, pcb.waiting, *pcb.completion - pcb.arrival,
                           *pcb.first_run - pcb.arrival} == metrics[pid - 1], "CT, WT, TAT o RT incorrectos");
    }
    for (const auto& frame : model.mmu().frames()) require(!frame.occupant, "RAM final ocupada");
    model.step();
    require(model.history().back().pid == 0 && model.memory_events().size() == expected_pids.size() &&
            hits + faults == expected_pids.size() && replacements <= faults, "Totales o historial final incorrectos");
    std::cout << "OK: escenario oficial " << (fifo ? "FIFO/RR" : "LRU/SRTF")
              << ", " << hits + faults << " referencias, " << hits << " hits, " << faults
              << " faults, " << replacements << " reemplazos\n";
}

std::size_t check_monitor(const sim::Runtime& runtime, const sim::Model& model) {
    const auto monitor = runtime.monitor_snapshot();
    require(!monitor.active && monitor.clock == model.clock() && monitor.busy_ticks == model.busy_ticks() &&
            monitor.quantum == model.quantum() && monitor.policy == model.policy() &&
            monitor.history.size() == model.history().size() &&
            monitor.processes.size() == model.processes().size() &&
            monitor.replacement_policy == model.mmu().replacement_policy(), "Instantanea CPU/RAM incoherente");
    for (const auto& [pid, pcb] : model.processes()) {
        const auto& monitored = monitor.processes.at(pid);
        require(monitored.state == pcb.state && monitored.remaining == pcb.remaining,
                "PCB incoherente en el monitor");
    }
    for (std::size_t i = 0; i < monitor.frames.size(); ++i) {
        const auto& from_monitor = monitor.frames[i].occupant;
        const auto& from_mmu = model.mmu().frames()[i].occupant;
        require(from_monitor.has_value() == from_mmu.has_value() &&
                (!from_monitor || (from_monitor->pid == from_mmu->pid && from_monitor->page == from_mmu->page)),
                "Marcos del monitor incoherentes");
    }
    std::vector<sim::MemoryEvent> replacements;
    for (const auto& event : model.memory_events())
        if (event.access.victim_page) replacements.push_back(event);
    const auto count = std::min<std::size_t>(8, replacements.size());
    const auto expected = std::span(replacements).last(count);
    require(std::ranges::equal(monitor.replacements, expected, same_event),
            "El monitor no conservo los reemplazos mas recientes en orden");
    return replacements.size();
}

void rr() {
    sim::Model model;
    require(model.create("P1", 5, 8, 2) == 1, "Primer PID incorrecto");
    require(model.create("P2", 3, 8, 1) == 2, "Segundo PID incorrecto");
    model.create("P3", 2, 8, 3);
    for (int i = 0; i < 10; ++i) { model.step(); invariant(model); }
    require(execution(model) == std::vector<int>({1,1,2,2,3,3,1,1,2,1}), "Gantt RR incorrecto");
    const auto& processes = model.processes();
    require(processes.at(1).completion == 10 && processes.at(2).completion == 9 &&
            processes.at(3).completion == 6, "Tiempos finales RR incorrectos");
    require(processes.at(1).waiting == 5 && processes.at(2).waiting == 6 &&
            processes.at(3).waiting == 4, "Espera RR incorrecta");
    require(processes.at(1).first_run == 0 && processes.at(2).first_run == 2 &&
            processes.at(3).first_run == 4, "Respuesta RR incorrecta");
    model.step();
    require(model.history().back().pid == 0 && model.busy_ticks() == 10 && model.clock() == 11,
            "IDLE incorrecto");

    sim::Model boundary;
    boundary.create("Antes", 1, 8);
    boundary.create("Exacto", 2, 8);
    boundary.create("Despues", 3, 8);
    for (int i = 0; i < 6; ++i) { boundary.step(); invariant(boundary); }
    require(execution(boundary) == std::vector<int>({1,2,2,3,3,3}), "Limites del quantum incorrectos");

    sim::Model unit;
    unit.set_policy(sim::Policy::RR, 1);
    unit.create("A", 2, 8);
    unit.create("B", 2, 8);
    for (int i = 0; i < 4; ++i) unit.step();
    require(execution(unit) == std::vector<int>({1,2,1,2}), "Quantum 1 incorrecto");
}

void srtf() {
    sim::Model model;
    model.set_policy(sim::Policy::SRTF);
    model.create("Job_A", 4, 8, 2);
    model.step();
    model.create("Job_B", 2, 8, 1);
    model.step();
    model.step();
    model.create("Job_C", 1, 8, 3);
    for (int i = 0; i < 4; ++i) { model.step(); invariant(model); }
    require(execution(model) == std::vector<int>({1,2,2,3,1,1,1}), "Traza SRTF incorrecta");
    require(model.processes().at(1).waiting == 3 && model.processes().at(2).waiting == 0 &&
            model.processes().at(3).waiting == 0, "Metricas SRTF incorrectas");

    sim::Model tie;
    tie.set_policy(sim::Policy::SRTF);
    tie.create("Largo", 6, 8);
    tie.step();
    tie.create("Corto", 2, 8, 5);
    tie.step();
    tie.create("Igual", 1, 8, 1);
    tie.step();
    require(tie.processes().at(2).completion == 3, "Un empate desapropio al actual");
    tie.step();
    require(tie.processes().at(3).completion == 4, "La prioridad altero SRTF");

    sim::Model ready_tie;
    ready_tie.set_policy(sim::Policy::SRTF);
    ready_tie.create("Primero", 2, 8, 5);
    ready_tie.create("Segundo", 2, 8, 1);
    ready_tie.step();
    require(ready_tie.processes().at(1).first_run == 0, "Desempate PID no determinista");
}

void batch() {
    sim::Model model;
    model.set_policy(sim::Policy::SRTF);
    model.load({{"Job_A", 4, 2, 0, 8}, {"Job_B", 2, 1, 1, 8}, {"Job_C", 1, 3, 3, 8}});
    require(model.processes().at(2).state == sim::State::New, "Llegada futura no es NEW");
    const auto* future_table = model.mmu().page_table(2);
    require(future_table && future_table->references.size() == 2, "NEW no tiene su tabla");
    check_mmu_mappings(model.mmu(), 2);
    require(!future_table->pages[0].present(), "NEW ocupa RAM");
    for (int i = 0; i < 7; ++i) { model.step(); invariant(model); }
    require(execution(model) == std::vector<int>({1,2,2,3,1,1,1}), "Batch SRTF incorrecto");
    require(model.processes().at(1).waiting == 3, "Espera batch incorrecta");
    try {
        model.load({{"Valido", 1, 3, 7, 8}, {"Pasado", 1, 3, 6, 8}});
        require(false, "Se acepto llegada pasada");
    } catch (const std::invalid_argument&) {}
    require(model.processes().size() == 3 && !model.mmu().page_table(4) &&
            !model.mmu().page_table(5) && model.create("Siguiente", 1, 8) == 4,
            "Carga fallida altero procesos, tablas o PID");
    sim::Model idle;
    idle.load({{"Futuro", 1, 3, 3, 8}});
    for (int i = 0; i < 4; ++i) { idle.step(); invariant(idle); }
    require(execution(idle) == std::vector<int>({0,0,0,1}), "No se respeto llegada con IDLE");
    require(idle.processes().at(1).waiting == 0 && idle.processes().at(1).first_run == 3,
            "NEW acumulo espera o respuesta");
    sim::Model rr_arrival;
    rr_arrival.load({{"A", 4, 3, 0, 8}, {"B", 1, 3, 2, 8}});
    for (int i = 0; i < 5; ++i) rr_arrival.step();
    require(execution(rr_arrival) == std::vector<int>({1,1,2,1,1}),
            "Llegada en limite de quantum incorrecta");
    sim::Model unordered;
    unordered.load({{"Tarde", 1, 3, 4, 8}, {"Temprano", 1, 3, 1, 8}});
    for (int i = 0; i < 5; ++i) unordered.step();
    require(execution(unordered) == std::vector<int>({0,2,0,0,1}), "Archivo desordenado incorrecto");
}

void switching() {
    sim::Model model;
    model.create("A", 5, 8);
    model.create("B", 2, 8);
    model.step();
    model.pause();
    require(model.processes().at(1).state == sim::State::Paused, "PAUSED no representado");
    model.set_policy(sim::Policy::SRTF);
    model.resume();
    model.step();
    require(model.processes().at(2).first_run == 1, "Cambio RR a SRTF no desapropio");
    model.set_policy(sim::Policy::RR, 1);
    for (int i = 0; i < 5; ++i) { model.step(); invariant(model); }
    require(model.busy_ticks() == 7 && model.processes().at(1).completion &&
            model.processes().at(2).completion, "Cambio de politica perdio procesos");
}

void boundary_states() {
    sim::Model rr;
    rr.create("A", 4, 8);
    rr.create("B", 1, 8);
    rr.resume();
    require(rr.processes().at(1).state == sim::State::Running && rr.clock() == 0,
            "start no despacho en t=0");
    rr.step(); rr.step();
    require(rr.processes().at(1).state == sim::State::Ready &&
            rr.processes().at(2).state == sim::State::Running, "RR no despacho en limite de quantum");
    require(rr.processes().at(2).remaining == 1 && !rr.processes().at(2).first_run,
            "Despacho consumio rafaga o fabrico respuesta");
    rr.pause();
    require(rr.processes().at(2).state == sim::State::Paused, "pause marco el proceso anterior");
    rr.resume(); rr.step();
    require(rr.processes().at(2).completion == 3 &&
            rr.processes().at(1).state == sim::State::Running, "No despacho tras finalizar");
    invariant(rr);

    sim::Model srtf;
    srtf.set_policy(sim::Policy::SRTF);
    srtf.load({{"A", 4, 2, 0, 8}, {"B", 2, 1, 1, 8}, {"C", 1, 3, 3, 8}});
    srtf.resume();
    srtf.step();
    require(srtf.clock() == 1 && srtf.processes().at(1).state == sim::State::Ready &&
            srtf.processes().at(2).state == sim::State::Running, "SRTF no desapropio en t=1");
    require(srtf.processes().at(2).remaining == 2 && srtf.processes().at(2).waiting == 0,
            "Se consumio anticipadamente el siguiente tick");
    srtf.step(); srtf.step();
    require(srtf.processes().at(3).state == sim::State::Running, "No despacho llegada en t=3");
    for (int i = 0; i < 4; ++i) srtf.step();
    require(execution(srtf) == std::vector<int>({1,2,2,3,1,1,1}), "Cambio el Gantt al corregir estados");
    invariant(srtf);

    sim::Model idle;
    idle.load({{"Futuro", 1, 3, 2, 8}});
    idle.step(); idle.step();
    require(idle.processes().at(1).state == sim::State::Running && idle.busy_ticks() == 0,
            "No despacho al salir de IDLE");

    sim::Runtime runtime;
    runtime.create("A", 8, 8, 3);
    runtime.start();
    runtime.set_policy(sim::Policy::SRTF, 2);
    runtime.create("B", 3, 8, 3);
    require(runtime.snapshot().processes().at(2).state == sim::State::Running,
            "create activo no actualizo el despacho");
    runtime.load({{"C", 1, 3, 0, 8}});
    require(runtime.snapshot().processes().at(3).state == sim::State::Running,
            "load activo no actualizo el despacho");
    runtime.pause();
    const auto paused = runtime.snapshot();
    require(paused.clock() == 0 && paused.busy_ticks() == 0 && paused.history().empty(),
            "Replanificar avanzo el reloj");
}

void parser() {
    sim::Runtime runtime;
    const std::vector<std::string> invalid = {
        "create", "create X", "create X 1", "create X 0 8", "create X -1 8",
        "create X 1 0", "create X 1 -8", "create X 1 8 0", "create X 1 8 6",
        "create X 1 8 2 extra", "create X 2x 8", "create X 1.5 8", "create X 1 8x",
        "create X 9999999999999999999999999999999 8", "create X 1 9999999999999999999",
        "set_repl", "set_repl RR", "set_repl lru", "set_repl FIFO extra",
        "pagefaults extra", "mem extra", "pagetable", "pagetable 1 extra", "pagetable abc",
        "pagetable 0", "pagetable -1", "pagetable 2147483648", "pagetable 1",
        "pcb", "pcb abc", "pcb 0", "pcb -1", "pcb 2147483648", "pcb 1", "pcb 1 extra",
        "set_sched", "set_sched FIFO", "set_sched rr", "set_sched RR 0",
        "set_sched RR -1", "set_sched SRTF 2", "set_sched RR 2 extra",
        "set_speed", "set_speed 49", "set_speed 5001", "set_speed abc",
        "ps extra", "gantt extra", "stats extra", "start extra", "pause extra",
        "help extra", "gui extra", "exit extra", "load", "load a b", "desconocido"
    };
    for (const auto& command : invalid) {
        std::ostringstream out;
        require(sim::execute_command(command, runtime, out), "Entrada invalida termino CLI");
        require(out.str().find("[ERROR") != std::string::npos, "Entrada invalida aceptada");
        const auto snapshot = runtime.snapshot();
        require(snapshot.processes().empty() && !snapshot.mmu().page_table(1),
                "Entrada invalida dejo un registro");
        require(snapshot.mmu().replacement_policy() == sim::ReplacementPolicy::FIFO,
                "Entrada invalida cambio el reemplazo");
    }
    std::ostringstream out;
    sim::execute_command("create P1 5 32", runtime, out);
    sim::execute_command("create P2 2 9 5", runtime, out);
    const auto created = runtime.snapshot();
    require(created.processes().at(1).priority == 3 && created.processes().at(2).priority == 5,
            "Prioridad por defecto o explicita incorrecta");
    require(created.mmu().page_table(1)->pages.size() == 4 &&
            created.mmu().page_table(2)->pages.size() == 2, "El parser no registro el tamano");
    runtime.start();
    sim::execute_command("set_repl LRU", runtime, out);
    require(runtime.snapshot().mmu().replacement_policy() == sim::ReplacementPolicy::LRU,
            "No se activo LRU durante la ejecucion");
    sim::execute_command("set_repl FIFO", runtime, out);
    require(runtime.snapshot().mmu().replacement_policy() == sim::ReplacementPolicy::FIFO,
            "No se reactivo FIFO");
    runtime.pause();
    sim::execute_command("set_sched RR", runtime, out);
    require(runtime.snapshot().quantum() == 2, "Quantum por defecto incorrecto");
    for (const auto& command : {"ps", "pcb 1", "gantt", "stats", "help", "load archivo.txt"})
        require(sim::execute_command(command, runtime, out), "Consulta termino CLI");
    require(out.str().find("N/A") != std::string::npos, "Metricas prematuras fabricadas");
    require(out.str().find("[ERROR") != std::string::npos, "Archivo inexistente aceptado");
    require(!sim::execute_command("exit", runtime, out), "exit no termino CLI");
}

void memory_queries() {
    using namespace std::chrono;
    sim::Runtime runtime;
    auto query = [&](const char* command) {
        std::ostringstream out;
        require(sim::execute_command(command, runtime, out), "Consulta de memoria termino CLI");
        return out.str();
    };
    runtime.create("Activo", 12, 8, 3);
    runtime.load({{"Futuro", 1, 3, 20, 9}, {"Reemplazos", 37, 3, 21, 512}});
    const auto empty = query("mem");
    for (std::size_t i = 0; i < sim::MMU::frame_count; ++i)
        require(empty.contains("Marco " + std::to_string(i) + " : [FREE]"), "Marco inicial no libre");
    require(empty.contains("FIFO | Conjunto Residente: 3 marcos por proceso") &&
            empty.contains("0 / 8 (0.00%)"), "Politica, cuota u ocupacion inicial incorrecta");
    const auto before = query("pagetable 1");
    require(before.contains("PID: 1") && before.contains("Tamano: 8 KB | Total Paginas: 1") &&
            before.contains("[0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0]") &&
            before.contains("\n0 | - | 0 | - | -\n"), "Tabla READY incorrecta");
    const auto future = query("pagetable 2");
    require(future.contains("PID: 2") && future.contains("Tamano: 9 KB | Total Paginas: 2") &&
            future.contains("\n0 | - | 0 | - | -\n1 | - | 0 | - | -\n"), "Tabla NEW incorrecta");
    require(query("help").contains("mem | pagetable <PID> | pagefaults"), "Consultas ausentes en help");
    const auto empty_history = query("pagefaults");
    require(empty_history.contains("Total Referencias: 0\nTotal Hits: 0 (0.00%)\n"
                                   "Total Faults: 0 (0.00%)\nTotal Reemplazos: 0 (0.00%)") &&
            !empty_history.contains(" | HIT | ") && !empty_history.contains(" | FAULT ("),
            "Historial inicial incorrecto");

    query("set_repl LRU");
    runtime.set_speed(150);
    runtime.launch();
    auto wait_for_tick = [&](sim::Tick tick) {
        const auto deadline = steady_clock::now() + seconds(5);
        while (runtime.monitor_snapshot().clock < tick && steady_clock::now() < deadline)
            std::this_thread::sleep_for(milliseconds(5));
        require(runtime.monitor_snapshot().clock >= tick, "Motor no avanzo para consultar memoria");
    };
    query("start");
    wait_for_tick(2);
    const auto running = query("mem");
    require(running.contains("Politica de Reemplazo: LRU") &&
            running.contains("Marco 0 : [PID 1 - Pag 0]") &&
            running.contains("1 / 8 (12.50%)"), "Mapa RAM durante la ejecucion incorrecto");
    require(query("pagetable 1").contains("\n0 | 0 | 1 | 1 | "), "Tabla RUNNING incorrecta");

    const auto active_history = query("pagefaults");
    const auto first = active_history.find("\n1 | 1 | 0 | FAULT (MARCO LIBRE) | 0 | - | LRU\n");
    const auto second = active_history.find("\n2 | 1 | 0 | HIT | 0 | - | LRU\n");
    require(second != std::string::npos && first < second, "Traza inicial desordenada o incorrecta");
    query("pause");
    const auto paused = runtime.snapshot();
    check_monitor(runtime, paused);
    const auto table = query("pagetable 1");
    require(paused.processes().at(1).state == sim::State::Paused &&
            table.contains("\n0 | 0 | 1 | 1 | " + std::to_string(paused.clock()) + "\n") &&
            query("mem") == running, "La pausa no conservo el marco y sus metadatos");
    const auto paused_history = query("pagefaults");
    query("set_repl FIFO");
    require(query("pagefaults") == paused_history, "Cambio la politica de los eventos anteriores");
    runtime.set_speed(50);
    query("start");
    wait_for_tick(59);
    query("pause");
    require(runtime.snapshot().processes().at(1).state == sim::State::Terminated &&
            query("pagetable 1") == before, "Tabla TERMINATED incorrecta");
    require(query("mem") == empty, "La RAM no quedo completamente libre");

    query("set_repl LRU");
    const auto finished = runtime.snapshot();
    const auto replacement_count = check_monitor(runtime, finished);
    std::cout << "OK: monitor con " << std::min<std::size_t>(8, replacement_count)
              << " de " << replacement_count << " reemplazos historicos\n";
    const auto& references = finished.mmu().page_table(3)->references;
    const auto& events = finished.memory_events();
    require(events.size() == 50 && finished.busy_ticks() == 50, "El historial incluyo ticks IDLE");
    // La MMU se prueba con victimas conocidas en mmu_replacement. Aqui se reproduce
    // la secuencia real para comprobar que el motor conserva todos sus resultados.
    sim::MMU expected;
    expected.register_process(3, 512, 37, references);
    std::size_t hits = 11, faults = 2, replacements = 0;
    const auto history = query("pagefaults");
    for (std::size_t i = 0; i < references.size(); ++i) {
        const sim::Tick tick = 22 + static_cast<sim::Tick>(i);
        const auto access = expected.access(3, i, tick);
        const auto& event = events[13 + i];
        require(event.tick == tick && event.pid == 3 && event.policy == sim::ReplacementPolicy::FIFO &&
                event.access.page == access.page && event.access.outcome == access.outcome &&
                event.access.frame == access.frame && event.access.victim_page == access.victim_page,
                "El historial perdio el resultado de un acceso");
        hits += access.outcome == sim::AccessOutcome::Hit;
        faults += access.outcome == sim::AccessOutcome::Fault;
        if (access.victim_page) {
            ++replacements;
            require(history.contains(std::to_string(tick) + " | 3 | " + std::to_string(access.page) +
                    " | FAULT (REEMPLAZO) | " + std::to_string(*access.frame) + " | " +
                    std::to_string(*access.victim_page) + " | FIFO\n"), "Reemplazo ausente de la traza");
        }
    }
    auto has_metric = [&](const char* label, std::size_t total) {
        return history.contains(label + std::to_string(total) + " (" +
                                std::to_string(2 * total) + ".00%)\n");
    };
    require(hits + faults == events.size() && replacements <= faults &&
            history.contains("Total Referencias: 50\n") && has_metric("Total Hits: ", hits) &&
            has_metric("Total Faults: ", faults) && has_metric("Total Reemplazos: ", replacements),
            "Totales o porcentajes de memoria incorrectos");
}

void concurrency() {
    using namespace std::chrono;
    sim::Runtime runtime;
    runtime.launch();
    runtime.set_speed(50);
    runtime.create("Inicial", 50, 8, 3);
    runtime.start();
    const auto deadline = steady_clock::now() + seconds(3);
    while (runtime.snapshot().clock() < 2 && steady_clock::now() < deadline)
        std::this_thread::sleep_for(milliseconds(5));
    require(runtime.snapshot().clock() >= 2, "Motor no avanzo");
    for (int i = 0; i < 100; ++i) {
        runtime.create("Concurrente", 1, 8, 3);
        runtime.set_policy(i % 2 ? sim::Policy::RR : sim::Policy::SRTF, 2);
        invariant(runtime.snapshot());
    }
    runtime.pause();
    const auto frozen = runtime.snapshot();
    std::this_thread::sleep_for(milliseconds(120));
    const auto still_paused = runtime.snapshot();
    require(still_paused.clock() == frozen.clock() &&
            still_paused.memory_events().size() == frozen.memory_events().size(),
            "pause no congelo el reloj y el historial de accesos");
    for (const auto& [pid, pcb] : frozen.processes()) {
        const auto& before = frozen.mmu().page_table(pid)->pages[0];
        const auto& after = still_paused.mmu().page_table(pid)->pages[0];
        require(before.frame == after.frame && before.load_tick == after.load_tick &&
                before.last_access_tick == after.last_access_tick, "pause altero la memoria");
    }
    runtime.start();
    runtime.start();
    const auto resume_deadline = steady_clock::now() + seconds(2);
    while (runtime.snapshot().clock() == frozen.clock() && steady_clock::now() < resume_deadline)
        std::this_thread::sleep_for(milliseconds(5));
    require(runtime.snapshot().clock() > frozen.clock(), "start no reanudo");
    runtime.shutdown();
    runtime.join();
    require(runtime.error().empty(), "Fallo interno del motor");

    sim::Runtime slow;
    slow.launch();
    slow.set_speed(5000);
    slow.start();
    std::this_thread::sleep_for(milliseconds(30));
    const auto before_exit = steady_clock::now();
    slow.shutdown();
    slow.join();
    require(steady_clock::now() - before_exit < milliseconds(500), "exit espero el tick completo");

    sim::Runtime paused;
    paused.launch();
    paused.shutdown();
    paused.join();
}
}

int main() {
    try {
        mmu_registration();
        std::cout << "OK: RAM, tablas de paginas y registro MMU\n";
        using sim::ReplacementPolicy;
        mmu_replacement(ReplacementPolicy::FIFO, ReplacementPolicy::FIFO, 0);
        mmu_replacement(ReplacementPolicy::LRU, ReplacementPolicy::LRU, 1);
        mmu_replacement(ReplacementPolicy::FIFO, ReplacementPolicy::LRU, 1);
        mmu_replacement(ReplacementPolicy::LRU, ReplacementPolicy::FIFO, 0);
        mmu_replacement(ReplacementPolicy::LRU, ReplacementPolicy::LRU, 0, true);
        mmu_saturation(1);
        mmu_saturation(2);
        mmu_invalid_access();
        std::cout << "OK: paginacion, FIFO/LRU, saturacion y accesos invalidos\n";
        model_memory();
        model_memory_saturation(sim::Policy::RR);
        model_memory_saturation(sim::Policy::SRTF);
        std::cout << "OK: memoria por tick, liberacion y aplazamiento RR/SRTF\n";
        official_scenario(true);
        official_scenario(false);
        rr();
        srtf();
        batch();
        switching();
        boundary_states();
        parser();
        memory_queries();
        std::cout << "OK: consultas CLI de memoria antes, durante y despues de ejecutar\n";
        concurrency();
        std::cout << "OK: RR, SRTF, batch, PCB, cambios, CLI y concurrencia\n";
    } catch (const std::exception& ex) {
        std::cerr << "FALLO: " << ex.what() << '\n';
        return 1;
    }
}
