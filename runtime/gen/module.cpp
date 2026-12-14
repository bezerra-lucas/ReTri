// Generate C for a whole NSO module (port of tools/gen.py).
#include "emu.hpp"
#include "gen_internal.hpp"
#include "lasgen.h"

#include <algorithm>
#include <chrono>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <functional>
#include <sstream>
#include <unordered_set>

namespace fs = std::filesystem;

namespace lasgen {

static int64_t sext26(uint32_t w) {
    int64_t v = w & 0x03FFFFFF;
    return v & 0x02000000 ? v - 0x04000000 : v;
}

static std::string fname(uint64_t a) { return "f_" + hexs(a); }

static std::string sanitize(const std::string &sym) {
    std::string s = "hle_";
    for (char ch : sym) s += (isalnum((unsigned char)ch) || ch == '_') ? ch : '_';
    return s;
}

static bool is_ident(char ch) { return isalnum((unsigned char)ch) || ch == '_'; }

// gen.GB_USE: re.compile(r'\bGB\b')
static bool uses_gb(const std::string &l) {
    for (size_t p = l.find("GB"); p != std::string::npos; p = l.find("GB", p + 1))
        if ((p == 0 || !is_ident(l[p - 1])) && (p + 2 >= l.size() || !is_ident(l[p + 2]))) return true;
    return false;
}

// gen.case_key / switch_on / rebase_patch (--dyn-base: jump table and dispatch switches compare window offsets, so
// their case labels stay constants; the hand-written patches' code addresses move with the window like the lifted
// ones)
static std::string case_key(uint64_t t) { return DYN_BASE ? hx(t - CANON) : hx(t); }
static std::string switch_on(const std::string &expr) { return DYN_BASE ? expr + " - GB" : expr; }

static std::string rebase_patch(const std::string &code) {
    if (!DYN_BASE) return code;
    // re.sub(r'\b0x(7[0-3][0-9a-f]{8})ull\b', gaddr(...), code)
    std::string out;
    size_t i = 0;
    auto hexd = [](char ch) { return (ch >= '0' && ch <= '9') || (ch >= 'a' && ch <= 'f'); };
    while (i < code.size()) {
        if (code.compare(i, 3, "0x7") == 0 && (i == 0 || !is_ident(code[i - 1])) && i + 15 <= code.size() &&
            code[i + 3] >= '0' && code[i + 3] <= '3') {
            bool ok = true;
            for (size_t k = i + 4; k < i + 12; k++) ok = ok && hexd(code[k]);
            if (ok && code.compare(i + 12, 3, "ull") == 0 && (i + 15 == code.size() || !is_ident(code[i + 15]))) {
                out += gaddr(std::stoull(code.substr(i + 2, 10), nullptr, 16));
                i += 15;
                continue;
            }
        }
        out += code[i++];
    }
    return out;
}

// ---------------------------------------------------------------- the module

struct Table {
    bool all = false;               // 'all': any instruction of the function
    std::vector<uint64_t> targets;  // resolved targets, sorted
};

struct Scan {
    std::set<uint64_t> labels, ext;
    std::map<uint64_t, Table> tables;
};

using Counter = std::vector<std::pair<std::string, int>>;  // (insertion order, as Python's Counter prints)

struct Module::Impl {
    std::vector<Brief> cache;
    Counter stats;
    std::unique_ptr<Emu> mu;
    std::set<uint64_t> refs;  // gen.Module._refs
    void count(const std::string &k) {
        for (auto &e : stats)
            if (e.first == k) {
                e.second++;
                return;
            }
        stats.push_back({k, 1});
    }
};

Module::Module(const std::string &name_, const std::string &path, uint64_t base_, const std::string &simd)
    : name(name_), nso(path), base(base_), lifter(base_, simd), impl(std::make_unique<Impl>()) {
    lo = base + nso.text.first;
    hi = base + nso.text.first + nso.text.second;
    words.resize(nso.text.second / 4);
    memcpy(words.data(), &nso.image[nso.text.first], words.size() * 4);
    impl->cache.resize(words.size());
}

Module::~Module() = default;

Insn Module::lift(uint64_t a) {
    try {
        return lifter.lift(word(a), a);
    } catch (const Unsupported &e) {
        return Insn::trap("rt_udf(c, " + gaddr(a) + "); /* " + e.what() + " */");
    }
}

const Module::Brief &Module::brief(uint64_t a) {
    Brief &b = impl->cache[(a - lo) / 4];
    if (!b.lifted) {
        try {
            Insn i = lifter.lift(word(a), a);
            b.kind = i.kind, b.target = i.target;
        } catch (const Unsupported &) {
            impl->count("unsupported");  // (gen.py counts each address once, as it caches the result)
            b.kind = Kind::trap, b.target = 0;
        }
        b.lifted = true;
    }
    return b;
}

// The generator proper: the parts of gen.Module that only module.cpp uses.
class Gen {
  public:
    Module &m;
    const PatchSet &ps;
    // gen.OPTNONE: functions built without optimisation (guest address -> its first instruction word, checked)
    std::map<uint64_t, uint32_t> optnone;
    Gen(Module &m_, const PatchSet &ps_) : m(m_), ps(ps_) {}

    std::vector<uint64_t> boundaries();
    Scan scan(uint64_t entry, uint64_t end);
    std::vector<std::string> emit_function(uint64_t entry, uint64_t end, const std::set<uint64_t> &labels,
                                           const std::map<uint64_t, Table> &tables,
                                           const std::map<uint64_t, std::string> &hle);

  private:
    bool lift_kind_in(uint64_t a, std::initializer_list<Kind> ks) {
        Kind k = m.brief(a).kind;
        for (Kind x : ks)
            if (k == x) return true;
        return false;
    }
    Emu &emu();
    bool jump_table(uint64_t br_pc, uint64_t entry, uint64_t end, std::vector<uint64_t> &out);
    std::vector<int> index_regs(uint64_t start, uint64_t at, int idx);
    bool emulate_table(uint64_t br_pc, uint64_t entry, uint64_t end, uint64_t start, int idx, int count,
                       uint64_t set_at, std::vector<uint64_t> &out);
    bool jump_table_taken(uint64_t br_pc, uint64_t entry, uint64_t end, std::vector<uint64_t> &out);
    bool jump_table_fallthrough(uint64_t br_pc, uint64_t entry, uint64_t end, std::vector<uint64_t> &out);
    bool computed_target(uint64_t br_pc, uint64_t entry);
    std::vector<std::string> render_single(const Insn &ins, uint64_t a,
                                           const std::function<std::string(uint64_t)> &jump);
};

std::vector<uint64_t> Gen::boundaries() {
    uint64_t b = m.base;
    std::set<uint64_t> starts;
    for (int64_t a : eh_frame_functions(m.nso)) starts.insert(b + (uint64_t)a);
    for (auto &s : m.nso.syms)
        if (s.shndx && (s.info & 0xF) == 2) starts.insert(b + s.value);
    for (auto &r : m.nso.relocs)
        if (r.type == R_AARCH64_RELATIVE) starts.insert(b + (uint64_t)r.add);
    std::vector<uint64_t> out;
    for (uint64_t a : starts)
        if (m.in_text(a)) out.push_back(a);
    return out;
}

// ------------------------------------------------------------ jump tables

Emu &Gen::emu() {
    if (!m.impl->mu) m.impl->mu = std::make_unique<Emu>(m.nso, m.base);
    return *m.impl->mu;
}

// Resolve `br xN` targets from a bounds-checked jump table; false if not one.
bool Gen::jump_table(uint64_t br_pc, uint64_t entry, uint64_t end, std::vector<uint64_t> &out) {
    if (jump_table_fallthrough(br_pc, entry, end, out)) return true;
    return jump_table_taken(br_pc, entry, end, out);
}

// The index register plus registers holding the same value in start..at: sources it was copied/masked from, and
// copies of those (the table lookup sometimes recomputes the index from another copy after the bounds check).
std::vector<int> Gen::index_regs(uint64_t start, uint64_t at, int idx) {
    auto copy_src = [](uint32_t w) -> int {
        if ((w & 0x7F800000) == 0x12000000) return (int)bits(w, 5, 5);   // AND (imm)
        if ((w & 0x7FE0FFE0) == 0x2A0003E0) return (int)bits(w, 16, 5);  // MOV (ORR with zr)
        if ((w & 0x7F800000) == 0x53000000 || (w & 0x7F800000) == 0x13000000)
            return (int)bits(w, 5, 5);  // UBFM/SBFM (uxtb, uxth, sxtw...)
        return -1;
    };
    std::set<int> regs = {idx};
    bool changed = true;
    while (changed) {
        changed = false;
        for (uint64_t a = start; a < at; a += 4) {
            uint32_t w = m.word(a);
            int rd = (int)(w & 31), src = copy_src(w);
            if (src < 0 || src >= 31 || rd >= 31) continue;
            for (auto [x, y] : {std::pair<int, int>{rd, src}, {src, rd}})
                if (regs.count(x) && !regs.count(y)) {
                    regs.insert(y);
                    changed = true;
                }
        }
    }
    return {regs.begin(), regs.end()};
}

// (gen.py _set_index: registers from 29 up are written as x29)
static void set_index(Emu &mu, const std::vector<int> &regs, uint64_t i) {
    for (int r : regs) mu.set_x(r < 29 ? r : 29, i);
}

// The br register's value (x30 for the zero register, as gen.py reads it); false if the evaluator could not know it
static bool read_target(Emu &mu, int rn, uint64_t &t) { return mu.get_x(rn < 29 ? rn : rn == 29 ? 29 : 30, t); }

// Reset the registers gen.py resets for each index value and replay address materialization (ADRP/ADR/ADD-imm)
// from the function entry, so table bases computed before loops or branches are known.
static void prime(Emu &mu, Module &m, uint64_t entry, uint64_t start) {
    for (int r = 0; r < 29; r++) mu.set_x(r, Emu::SCRATCH_MEM + 0x80000);
    mu.set_sp(Emu::SCRATCH_MEM + 0x80000);
    for (uint64_t a2 = entry; a2 < start; a2 += 4) {
        uint32_t w2 = m.word(a2);
        if ((w2 & 0x1F000000) == 0x10000000 || (w2 & 0xFF800000) == 0x91000000) mu.step(a2);
    }
}

// single-step (gen.py: Unicorn's `until` is unreliable mid translation-block)
static bool step_to(Emu &mu, uint64_t frm, uint64_t to) {
    uint64_t pc = frm;
    for (int k = 0; k < 64; k++) {
        if (pc == to) return true;
        mu.step(pc);
        pc = mu.pc;
    }
    return false;
}

// One index value's run (body: false if it doesn't reach the br with a target in the function), trying both outcomes
// of each condition on unknown flags (Emu::begin_paths): Unicorn ran one of those paths, so a target every path reaches
// is the one it found. More paths than this: a plain run, where such a condition stops the table.
static bool run_index(Emu &mu, const std::function<bool(uint64_t &)> &body, uint64_t &t) {
    constexpr size_t MAX_PATHS = 16;
    mu.begin_paths();
    std::vector<std::vector<bool>> todo = {{}};
    std::vector<Emu::PathEnd> ends;
    bool ok = true, have = false;
    while (!todo.empty()) {
        std::vector<bool> ch = std::move(todo.back());
        todo.pop_back();
        mu.retry(ch);
        uint64_t got = 0;
        bool reached;
        try {
            reached = body(got);
        } catch (const EmuFork &) {
            if (ends.size() + todo.size() + 2 > MAX_PATHS) {
                mu.retry({});
                mu.end_paths({});
                try {
                    return body(t);
                } catch (const EmuFault &) {
                    return false;
                }
            }
            ch.push_back(false);
            todo.push_back(ch);
            ch.back() = true;
            todo.push_back(ch);
            continue;
        } catch (const EmuFault &) {
            reached = false;
        }
        ends.push_back(mu.path_end());
        if (!reached || (have && got != t)) ok = false;
        t = got, have = true;
    }
    mu.end_paths(ends);
    return ok;
}

static void sorted_unique(std::vector<uint64_t> &v) {
    std::sort(v.begin(), v.end());
    v.erase(std::unique(v.begin(), v.end()), v.end());
}

// Run start..br for each index value (set at address set_at), collect targets.
bool Gen::emulate_table(uint64_t br_pc, uint64_t entry, uint64_t end, uint64_t start, int idx, int count,
                        uint64_t set_at, std::vector<uint64_t> &out) {
    Emu &mu = emu();
    int rn = (int)bits(m.word(br_pc), 5, 5);
    std::vector<uint64_t> targets;
    for (int i = 0; i < count; i++) {
        uint64_t t;
        if (!run_index(mu,
                       [&](uint64_t &got) {
                           prime(mu, m, entry, start);
                           if (set_at != start && !step_to(mu, start, set_at)) return false;
                           set_index(mu, {idx}, (uint64_t)i);
                           if (!step_to(mu, set_at, br_pc)) return false;
                           return read_target(mu, rn, got) && entry <= got && got < end && got % 4 == 0;
                       },
                       t))
            return false;
        targets.push_back(t);
    }
    sorted_unique(targets);
    out = std::move(targets);
    return true;
}

// Form: cmp idx, #N ; b.ls/b.lo table ... table: <address math> ; br
bool Gen::jump_table_taken(uint64_t br_pc, uint64_t entry, uint64_t end, std::vector<uint64_t> &out) {
    // start of the block holding the br
    uint64_t s = br_pc;
    while (s >= entry + 4 && br_pc - (s - 4) <= 4 * 12 && lift_kind_in(s - 4, {Kind::op, Kind::asm_})) s -= 4;
    for (uint64_t g = entry; g < end; g += 4) {
        uint32_t w = m.word(g);
        if ((w & 0xFF000010) != 0x54000000 || (bits(w, 0, 4) != 9 && bits(w, 0, 4) != 3)) continue;
        uint64_t t = g + (uint64_t)(sext(bits(w, 5, 19), 19) * 4);
        if (t != s) continue;
        uint32_t cw = g >= entry + 4 ? m.word(g - 4) : 0;
        if ((cw & 0x7F80001F) != 0x7100001F || bits(cw, 22, 1)) continue;
        int limit = (int)bits(cw, 10, 12);
        int count = bits(w, 0, 4) == 9 ? limit + 1 : limit;
        if (count <= 0 || count > 4096) continue;
        return emulate_table(br_pc, entry, end, s, (int)bits(cw, 5, 5), count, s, out);
    }
    return false;
}

bool Gen::jump_table_fallthrough(uint64_t br_pc, uint64_t entry, uint64_t end, std::vector<uint64_t> &out) {
    int rn = (int)bits(m.word(br_pc), 5, 5);
    // find the guarding b.hi / b.hs and its cmp, scanning backwards
    uint64_t a = br_pc - 4;
    bool have_guard = false, have_cmp = false;
    uint64_t guard = 0, cmp = 0;
    while (a >= entry && br_pc - a <= 4 * 16) {
        uint32_t w = m.word(a);
        if ((w & 0xFF000010) == 0x54000000 && (bits(w, 0, 4) == 8 || bits(w, 0, 4) == 2)) {
            guard = a, have_guard = true;
            break;
        }
        if (lift_kind_in(a, {Kind::b, Kind::bl, Kind::blr, Kind::br, Kind::ret, Kind::trap})) return false;
        if (a < 4) break;
        a -= 4;
    }
    if (!have_guard) return false;
    a = guard - 4;
    while (a >= entry && guard - a <= 4 * 8) {
        uint32_t w = m.word(a);
        // SUBS (imm) with Rd = zr, i.e. CMP #imm
        if ((w & 0x7F80001F) == 0x7100001F) {
            cmp = a, have_cmp = true;
            break;
        }
        if (m.brief(a).kind != Kind::op) return false;
        a -= 4;
    }
    if (!have_cmp) return false;
    uint32_t w = m.word(cmp);
    if (bits(w, 22, 1)) return false;
    int limit = (int)bits(w, 10, 12);
    int count = bits(m.word(guard), 0, 4) == 8 ? limit + 1 : limit;
    if (count <= 0 || count > 4096) return false;
    int idx = (int)bits(w, 5, 5);
    // window start: back from cmp to the first control-flow instruction
    uint64_t start = cmp;
    while (start >= entry + 4 && cmp - (start - 4) <= 4 * 12 && lift_kind_in(start - 4, {Kind::op, Kind::asm_}))
        start -= 4;
    // (through the br: EoW's echo summon code, main+0x4367ac on 1.0.2, does `cmp w8, #12; b.hi; and x8, x0, #0xff` and
    // indexes with that x8, so x0 must hold the index too - with only w8 set, every value read the same case, the
    // others looked unreached and the orphan pass split the function there: issues #87, #89)
    std::vector<int> idx_regs = index_regs(start, br_pc, idx);
    Emu &mu = emu();
    std::vector<uint64_t> targets;
    for (int i = 0; i < count; i++) {
        uint64_t t;
        if (!run_index(mu,
                       [&](uint64_t &got) {
                           prime(mu, m, entry, start);
                           if (!step_to(mu, start, cmp)) return false;
                           set_index(mu, idx_regs, (uint64_t)i);
                           if (!step_to(mu, cmp, br_pc)) return false;
                           return read_target(mu, rn, got) && entry <= got && got < end && got % 4 == 0;
                       },
                       t))
            return false;
        targets.push_back(t);
    }
    sorted_unique(targets);
    out = std::move(targets);
    return true;
}

// ------------------------------------------------------------ functions

// True if the br register comes from address arithmetic (a table) rather than a load.
bool Gen::computed_target(uint64_t br_pc, uint64_t entry) {
    uint32_t rn = bits(m.word(br_pc), 5, 5);
    uint64_t a = br_pc - 4;
    while (a >= entry && br_pc - a <= 4 * 16) {
        uint32_t w = m.word(a);
        if (!lift_kind_in(a, {Kind::op, Kind::asm_})) return false;
        if ((w & 31) == rn) {
            if ((w & 0x1F000000) == 0x0B000000) return true;  // ADD/SUB (shifted or extended register)
            if ((w & 0x9F000000) == 0x10000000) return true;  // ADR
            return false;
        }
        a -= 4;
    }
    return false;
}

// Collect labels and external entries referenced by a function.
Scan Gen::scan(uint64_t entry, uint64_t end) {
    Scan r;
    r.labels.insert(entry);
    bool terminated = false;
    for (uint64_t a = entry; a < end; a += 4) {
        const Module::Brief &ins = m.brief(a);
        if (ins.kind == Kind::b || ins.kind == Kind::bcond) {
            uint64_t t = ins.target;
            if (entry <= t && t < end) r.labels.insert(t);
            else if (m.in_text(t)) r.ext.insert(t);
        } else if (ins.kind == Kind::bl) {
            if (m.in_text(ins.target)) r.ext.insert(ins.target);
        } else if (ins.kind == Kind::br) {
            std::vector<uint64_t> jt;
            if (jump_table(a, entry, end, jt) && !jt.empty()) {
                r.labels.insert(jt.begin(), jt.end());
                r.tables[a].targets = std::move(jt);
                m.impl->count("jumptables");
            } else if (computed_target(a, entry)) {
                // unresolved table jump: allow jumping to any instruction of the function
                r.tables[a].all = true;
                m.impl->count("br_all_labels");
            } else {
                m.impl->count("br_dispatch");
            }
        }
        terminated = ins.kind == Kind::b || ins.kind == Kind::br || ins.kind == Kind::ret || ins.kind == Kind::trap;
    }
    if (!terminated && end < m.hi) r.ext.insert(end);
    return r;
}

// C for one lifted instruction (no batching); used for hook sites.
std::vector<std::string> Gen::render_single(const Insn &ins, uint64_t a,
                                            const std::function<std::string(uint64_t)> &jump) {
    switch (ins.kind) {
        case Kind::asm_: return {emit_asm_batch({ins.asm_.get()})};
        case Kind::op:
        case Kind::trap: return {ins.code};
        case Kind::b: return {jump(ins.target)};
        case Kind::bcond: return {"if (" + ins.cond + ") { " + jump(ins.target) + " }"};
        case Kind::bl: {
            uint64_t t = ins.target;
            if (m.in_text(t)) {
                m.impl->refs.insert(t);
                return {"c->x[30] = " + gaddr(a + 4) + "; " + fname(t) + "(c);"};
            }
            return {"c->x[30] = " + gaddr(a + 4) + "; c->pc = " + gaddr(t) + "; rt_dispatch(c);"};
        }
        case Kind::blr: return {"c->pc = " + ins.target_text() + "; c->x[30] = " + gaddr(a + 4) + "; rt_dispatch(c);"};
        case Kind::br: return {"c->pc = " + ins.target_text() + "; __attribute__((musttail)) return rt_dispatch(c);"};
        case Kind::ret: return {"return;"};
    }
    throw Unsupported("kind");
}

// ---------------------------------------------------------------- hot registers (--hot-regs)

// gen.parse_hot_regs: the guest addresses of a hot_functions_*.txt list that belong to this module ("<module> <hex
// offset>", the offset from the module's base; a bare hex address is absolute).
static std::set<uint64_t> parse_hot_regs(const std::string &text, const std::string &module, uint64_t base) {
    std::set<uint64_t> hot;
    std::istringstream f(text);
    std::string line;
    while (std::getline(f, line)) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        size_t a = line.find_first_not_of(" \t");
        if (a == std::string::npos || line[a] == '#') continue;
        size_t b = line.find_last_not_of(" \t");
        line = line.substr(a, b - a + 1);
        size_t sp = line.find(' ');
        uint64_t off = 0;
        if (sp != std::string::npos) {  // "<module> <offset>"
            std::string mod = line.substr(0, sp);
            if (mod != "main" && mod != "sdk") continue;
            const char *p = line.c_str() + sp + 1;
            char *end = nullptr;
            off = strtoull(p, &end, 16);
            if (end == p || *end) continue;
            if (mod == module) hot.insert(base + off);
        } else {  // a bare address
            char *end = nullptr;
            off = strtoull(line.c_str(), &end, 16);
            if (end == line.c_str() || *end) continue;
            hot.insert(off);
        }
    }
    return hot;
}

// gen.hot_registers: keep the x registers a hot function uses in locals: loaded at the function's entry, written back
// before a call, a return or a tail branch (sync: line -> 'call' / 'ret' / 'tail'), and reloaded after a call. Safe
// only where the function's lines are the only writer of c->x: the caller excludes inline asm, hooks, patches, traps
// and br (which drops into the label dispatcher). x29 (the frame pointer a backtrace walks) and x30 (the link register
// every call writes) stay in the context. Leaves `lines` as they are when no register is used often enough to pay for
// the sync.
enum SyncRole { SYNC_CALL, SYNC_RET, SYNC_TAIL };
constexpr int HOT_MIN_REFS = 2;  // a register touched once does not pay for its load and store
constexpr int HOT_MAX_REGS = 8;  // bounds the locals a function keeps live (x86-64 has 14 general registers)

// The x register a "c->x[<n>]" at `at` names, or -1 (and how many bytes the text takes).
static int x_at(const std::string &s, size_t at, size_t &len) {
    len = 0;
    if (s.compare(at, 5, "c->x[") != 0) return -1;
    size_t i = at + 5;
    int r = 0;
    while (i < s.size() && s[i] >= '0' && s[i] <= '9' && r < 10000) r = r * 10 + (s[i++] - '0');
    if (i == at + 5 || i >= s.size() || s[i] != ']') return -1;
    len = i + 1 - at;
    return r;
}

static bool hot_registers(std::vector<std::string> &lines, const std::map<size_t, SyncRole> &sync) {
    std::map<int, int> count;
    for (size_t i = 2; i + 1 < lines.size(); i++) {
        if (sync.count(i)) continue;
        for (size_t p = lines[i].find("c->x["); p != std::string::npos; p = lines[i].find("c->x[", p + 1)) {
            size_t n;
            int r = x_at(lines[i], p, n);
            if (r >= 0 && r < 29) count[r]++;
        }
    }
    int calls = 0;
    for (auto &s : sync)
        if (s.second == SYNC_CALL) calls++;
    int cost = 1 + (int)sync.size() + calls;  // per cached register: its load, a store at each sync, a reload after a call
    std::vector<std::pair<int, int>> keep;    // (count, register)
    for (auto &c : count)
        if (c.second >= HOT_MIN_REFS && c.second > 2 * cost) keep.push_back({c.second, c.first});
    if (keep.empty()) return false;
    std::sort(keep.begin(), keep.end(), [](const std::pair<int, int> &a, const std::pair<int, int> &b) {
        return a.first != b.first ? a.first > b.first : a.second < b.second;
    });
    if (keep.size() > (size_t)HOT_MAX_REGS) keep.resize((size_t)HOT_MAX_REGS);
    std::sort(keep.begin(), keep.end(), [](const std::pair<int, int> &a, const std::pair<int, int> &b) {
        return a.second < b.second;
    });
    std::map<int, std::string> name;
    for (auto &k : keep) name[k.second] = cat("c_x", k.second);
    std::vector<std::string> store, reload;
    for (auto &k : keep) store.push_back(cat("    c->x[", k.second, "] = c_x", k.second, ";"));
    for (auto &k : keep) reload.push_back(cat("    c_x", k.second, " = c->x[", k.second, "];"));
    auto rewrite = [&](const std::string &s) {
        std::string o;
        size_t i = 0;
        for (;;) {
            size_t p = s.find("c->x[", i);
            if (p == std::string::npos) {
                o.append(s, i, std::string::npos);
                break;
            }
            o.append(s, i, p - i);
            size_t n;
            int r = x_at(s, p, n);
            auto it = r >= 0 ? name.find(r) : name.end();
            if (it != name.end()) o += it->second;
            else o.append(s, p, r >= 0 ? n : 5);
            i = p + (r >= 0 ? n : 5);
        }
        return o;
    };
    std::vector<std::string> out(lines.begin(), lines.begin() + 2);
    for (auto &k : keep) out.push_back(cat("    uint64_t c_x", k.second, " = c->x[", k.second, "];"));
    for (size_t i = 2; i + 1 < lines.size(); i++) {
        auto s = sync.find(i);
        if (s != sync.end()) out.insert(out.end(), store.begin(), store.end());
        out.push_back(rewrite(lines[i]));
        if (s != sync.end() && s->second == SYNC_CALL) out.insert(out.end(), reload.begin(), reload.end());
    }
    out.push_back(lines.back());
    lines.swap(out);
    return true;
}

std::vector<std::string> Gen::emit_function(uint64_t entry, uint64_t end, const std::set<uint64_t> &labels_in,
                                            const std::map<uint64_t, Table> &tables,
                                            const std::map<uint64_t, std::string> &hle) {
    std::vector<std::string> out = {std::string(optnone.count(entry) ? "__attribute__((optnone)) " : "") + "void " +
                                    fname(entry) + "(Cpu *c) {"};
    auto h = hle.find(entry);
    if (h != hle.end()) {
        out.push_back("    " + sanitize(h->second) + "(c);");
        out.push_back("}");
        return out;
    }
    out.push_back("    FN_ENTER(" + gaddr(entry) + ");");
    std::vector<std::shared_ptr<AsmInsn>> batch;  // (kept alive here: each lifted Insn is a temporary)
    auto &refs = m.impl->refs;
    // --hot-regs: the lines whose Cpu context must be current before it runs (and, for a call, reloaded after)
    bool cache_ok = !m.hot.empty() && m.hot.count(entry) && !optnone.count(entry);
    std::map<size_t, SyncRole> sync;
    auto mark = [&](SyncRole role) { sync[out.size() - 1] = role; };
    auto emit_batch = [&] {
        std::vector<const AsmInsn *> b;
        for (auto &x : batch) b.push_back(x.get());
        return emit_asm_batch(b);
    };

    auto flush = [&] {
        if (!batch.empty()) {
            out.push_back("    " + emit_batch());
            batch.clear();
        }
    };

    std::function<std::string(uint64_t)> jump = [&](uint64_t t) -> std::string {
        if (entry <= t && t < end) return "goto L_" + hexs(t) + ";";
        if (!m.in_text(t)) return "c->pc = " + gaddr(t) + "; __attribute__((musttail)) return rt_dispatch(c);";
        refs.insert(t);
        return "__attribute__((musttail)) return " + fname(t) + "(c);";
    };

    // Functions with jump tables also get the all-instruction fallback: a table whose emulation missed some cases then
    // still reaches the right instruction instead of aborting.
    bool all_labels = !tables.empty();
    std::set<uint64_t> labels_own;
    const std::set<uint64_t> *labels = &labels_in;
    auto own = [&] {
        if (labels != &labels_own) {
            labels_own = *labels;
            labels = &labels_own;
        }
    };
    if (all_labels) {
        labels_own.clear();
        for (uint64_t a = entry; a < end; a += 4) labels_own.insert(labels_own.end(), a);
        labels = &labels_own;
    }
    bool hooks_here = false;
    for (uint64_t a = entry; a < end && !hooks_here; a += 4) hooks_here = ps.hooks.count(a);
    if (hooks_here) {  // (a hook's jump targets need their labels)
        own();
        for (uint64_t a = entry; a < end; a += 4) {
            auto it = ps.hooks.find(a);
            if (it == ps.hooks.end()) continue;
            for (uint64_t t : it->second.targets) {
                if (!(entry <= t && t < end)) {
                    char b[160];
                    snprintf(b, sizeof b, "hook %#llx: target %#llx is outside its function", (unsigned long long)a,
                             (unsigned long long)t);
                    throw GenError(b);
                }
                labels_own.insert(t);
            }
        }
    }
    Kind last = Kind::op;
    bool have_last = false;
    for (uint64_t a = entry; a < end; a += 4) {
        const Insn ins = m.lift(a);
        if (labels->count(a)) {
            flush();
            out.push_back("L_" + hexs(a) + ":;");
        }
        auto hk = ps.hooks.find(a);
        if (hk != ps.hooks.end()) {  // hook site (patches HOOKS): the runtime decides, the instruction stays as it is
            flush();
            cache_ok = false;
            uint32_t w = m.image_word(a);
            if (w != hk->second.word) {
                char b[160];
                snprintf(b, sizeof b, "hook %#llx: instruction %#010x, expected %#010x", (unsigned long long)a, w,
                         hk->second.word);
                throw GenError(b);
            }
            std::string body = join(render_single(ins, a, jump), " ");
            std::vector<std::string> jumps;
            int k = 0;
            for (uint64_t t : hk->second.targets) jumps.push_back(cat("else if (h_ == ", k++ + 2, ") goto L_", hexs(t), ";"));
            char cm[64];
            snprintf(cm, sizeof cm, "%#llx", (unsigned long long)a);
            out.push_back("    { int h_ = rt_hook(c, " + gaddr(a) + "); if (h_ == 0) { " + body + " } " + join(jumps, " ") +
                          " }  /* " + cm + ": hook (runtime/hle/hooks.c) */");
            last = Kind::op, have_last = true;
            continue;
        }
        auto pt = ps.patches.find(a);
        if (pt != ps.patches.end()) {  // hand-written replacement for one instruction (patches.cpp)
            flush();
            cache_ok = false;
            out.push_back("    " + rebase_patch(pt->second(m, a)));
            last = Kind::op, have_last = true;
            continue;
        }
        Kind k = ins.kind;
        if (k == Kind::asm_) {
            cache_ok = false;
            if (batch.size() >= 24) flush();
            batch.push_back(ins.asm_);
            try {
                emit_batch();
            } catch (const Unsupported &) {
                batch.pop_back();
                flush();
                batch.push_back(ins.asm_);
            }
            last = k, have_last = true;
            continue;
        }
        flush();
        if (k == Kind::op || k == Kind::trap) {
            out.push_back("    " + ins.code);
            if (k == Kind::trap) cache_ok = false;
            else if (ins.code.compare(0, 7, "rt_svc(") == 0) mark(SYNC_CALL);
        } else if (k == Kind::b) {
            out.push_back("    " + jump(ins.target));
            if (!(entry <= ins.target && ins.target < end)) mark(SYNC_TAIL);
        } else if (k == Kind::bcond) {
            out.push_back("    if (" + ins.cond + ") { " + jump(ins.target) + " }");
            if (!(entry <= ins.target && ins.target < end)) mark(SYNC_TAIL);
        } else if (k == Kind::bl) {
            uint64_t t = ins.target;
            if (m.in_text(t)) {
                refs.insert(t);
                out.push_back("    c->x[30] = " + gaddr(a + 4) + "; " + fname(t) + "(c);");
            } else {
                out.push_back("    c->x[30] = " + gaddr(a + 4) + "; c->pc = " + gaddr(t) + "; rt_dispatch(c);");
            }
            mark(SYNC_CALL);
        } else if (k == Kind::blr) {
            out.push_back("    c->pc = " + ins.target_text() + "; c->x[30] = " + gaddr(a + 4) + "; rt_dispatch(c);");
            mark(SYNC_CALL);
        } else if (k == Kind::br) {
            cache_ok = false;  // (a table's labels are reached from the dispatcher at the end of the function)
            auto jt = tables.find(a);
            if (jt != tables.end() && jt->second.all) {
                out.push_back("    c->pc = " + ins.target_text() + "; goto L_dispatch;");
                continue;  // (gen.py: `last` stays as it was)
            }
            if (jt != tables.end()) {
                std::vector<std::string> cases;
                for (uint64_t t : jt->second.targets) cases.push_back("case " + case_key(t) + ": goto L_" + hexs(t) + ";");
                out.push_back("    switch (" + switch_on(ins.target_text()) + ") { " + join(cases, " ") + " default: break; }");
                out.push_back("    c->pc = " + ins.target_text() + "; goto L_dispatch;");
                continue;
            }
            out.push_back("    c->pc = " + ins.target_text() + "; __attribute__((musttail)) return rt_dispatch(c);");
        } else if (k == Kind::ret) {
            out.push_back("    return;");
            mark(SYNC_RET);
        }
        last = k, have_last = true;
    }
    flush();
    bool terminal = have_last && (last == Kind::b || last == Kind::br || last == Kind::ret || last == Kind::trap);
    if (!terminal) {
        if (end < m.hi) {
            out.push_back("    " + jump(end));
            mark(SYNC_TAIL);
        } else {
            out.push_back("    rt_udf(c, " + gaddr(end) + ");");
            cache_ok = false;
        }
    }
    if (all_labels) {
        cache_ok = false;
        out.push_back("L_dispatch:");
        std::string cases;
        for (uint64_t t = entry; t < end; t += 4) {
            if (t != entry) cases += " ";
            cases += "case " + case_key(t) + ": goto L_" + hexs(t) + ";";
        }
        out.push_back("    switch (" + switch_on("c->pc") + ") { " + cases + " default: break; }");
        out.push_back("    __attribute__((musttail)) return rt_dispatch(c);");
    }
    out.push_back("}");
    if (cache_ok) hot_registers(out, sync);
    if (DYN_BASE)
        for (auto &l : out)
            if (uses_gb(l)) {
                out.insert(out.begin() + 1, "    const uint64_t GB = lasgame_gb;");
                break;
            }
    return out;
}

// ---------------------------------------------------------------- the run (gen.main)

static void write_if_changed(const fs::path &path, const std::string &text) {
    // Leaves unchanged chunks untouched so make only recompiles what a patch affected.
    {
        std::ifstream f(path, std::ios::binary);
        if (f) {
            std::stringstream ss;
            ss << f.rdbuf();
            if (ss.str() == text) return;
        }
    }
    std::ofstream f(path, std::ios::binary | std::ios::trunc);
    f.write(text.data(), (std::streamsize)text.size());
    if (!f) throw GenError("cannot write " + path.string());
}

struct SavedBounds {
    const char *key, *what;
    std::vector<uint64_t> offsets;
};
static const std::vector<SavedBounds> &saved_bounds() {
    static const std::vector<SavedBounds> b = {
#include "chunk_bounds.inc"
    };
    return b;
}

// A file's contents; false if it can't be read
static bool read_file(const char *path, std::string &out) {
    std::ifstream f(fs::u8path(path), std::ios::binary);
    if (!f) return false;
    std::stringstream ss;
    ss << f.rdbuf();
    out = ss.str();
    return true;
}

// gen.table_base_adr: true if the ADR at word i is a jump table's base (newer compilers: adr xT, case0; ldrb wI,
// [table, idx]; add xT, xT, wI, sxtw #2; br xT): its target is a case label, not a function, and must not split the
// function.
static bool table_base_adr(const Module &m, size_t i) {
    std::set<uint32_t> regs = {m.words[i] & 31};
    for (size_t k = i + 1; k < m.words.size() && k < i + 9; k++) {
        uint32_t w = m.words[k];
        if ((w & 0xFFFFFC1F) == 0xD61F0000) return regs.count((uint32_t)bits(w, 5, 5)) != 0;  // BR
        if ((w & 0x1F000000) == 0x0B000000 && regs.count((uint32_t)bits(w, 5, 5)))
            regs.insert(w & 31);  // ADD/SUB (shifted or extended register)
        else if ((w & 0x7C000000) == 0x14000000 || (w & 0xFE000000) == 0x54000000 || (w & 0xFE000000) == 0xD6000000)
            return false;  // other branches
    }
    return false;
}

struct Run {
    const LasgenOptions &o;
    void log(const char *fmt, ...) {
        char b[2048];
        va_list ap;
        va_start(ap, fmt);
        vsnprintf(b, sizeof b, fmt, ap);
        va_end(ap);
        if (o.log) o.log(o.ud, b);
        else fprintf(stderr, "%s\n", b), fflush(stderr);
    }
    void check_cancel() {
        if (o.cancel && *o.cancel) throw GenError("cancelled");
    }
};

static std::string stats_text(const Counter &c) {
    std::string s = "{";
    for (size_t i = 0; i < c.size(); i++) s += cat(i ? ", " : "", "'", c[i].first, "': ", c[i].second);
    return s + "}";
}

static void run(const LasgenOptions &o) {
    Run r{o};
    DYN_BASE = o.dyn_base;
    const std::string name = o.name;
    // (first: a generator that ends early still shows it started)
    r.log("%s: started", name.c_str());
    auto t0 = std::chrono::steady_clock::now();
    auto secs = [&] {
        return (long)std::chrono::duration_cast<std::chrono::seconds>(std::chrono::steady_clock::now() - t0).count();
    };
    Module m(name, o.nso, o.base, o.simd ? o.simd : "asm");
    const char *hot_regs = o.hot_regs && *o.hot_regs ? o.hot_regs : getenv("LARECOMP_HOT_REGS");
    if (hot_regs && *hot_regs) {
        std::string text;
        if (!read_file(hot_regs, text)) throw GenError(cat("cannot read ", hot_regs));
        m.hot = parse_hot_regs(text, name, o.base);
        r.log("%s: %zu hot functions for the register cache (%s)", name.c_str(), m.hot.size(), hot_regs);
    }
    PatchSet ps;
    std::string version;
    const std::string game = o.game && *o.game ? o.game : "la";
    const OtherGame *ob = nullptr;  // (another game: main's build, its own address table)
    std::map<uint64_t, uint32_t> optnone;
    if (game != "la") {
        // another game on the same engine (runtime/game_addresses/games.h): no LA patches or hooks (all of them are
        // LA addresses)
        const OtherGame *og = other_game(game);
        if (!og) throw GenError("unknown game " + game);
        if (name == "main") ob = other_build(m.nso.build_id);
        if (name == "main" && (!ob || ob->key != game)) {
            std::string bid = m.nso.build_id.substr(0, 16);
            for (auto &ch : bid) ch = (char)toupper((unsigned char)ch);
            throw GenError("main build ID " + bid + " is not " + game);
        }
        r.log("%s: game %s%s%s (no LA patches)", name.c_str(), og->label, ob ? " " : "", ob ? ob->release : "");
        build_other_patches(game, ob ? &other_table(*ob) : nullptr, m, ps, optnone);
        const char *trace = getenv("GEN_TRACE_STORE_OFF");
        if (name == "main" && trace && *trace) {
            int n = add_trace_store_patches(m, ps, trace);
            r.log("%s: %d stores to %s traced", name.c_str(), n, trace_store_offsets_text().c_str());
        }
    } else if (name == "main") {
        version = version_for_build_id(m.nso.build_id);
        PATCH_ADDRESSES = &address_table(version);
        ps = build_patches(version);
        const GameVersion *gv = nullptr;
        for (int i = 0; i < GAME_VERSION_COUNT; i++)
            if (version == GAME_VERSIONS[i].key) gv = &GAME_VERSIONS[i];
        r.log("%s: game version %s (build %.16s), address table %s", name.c_str(), gv->label, gv->build_id,
              version.c_str());
    }
    Gen g(m, ps);
    g.optnone = optnone;
    std::vector<uint64_t> starts = g.boundaries();
    std::map<uint64_t, std::string> hle;
    std::string hle_text;
    if (o.hle_text) hle_text = o.hle_text;
    if (o.hle_text || (o.hle && read_file(o.hle, hle_text))) {
        {
            std::istringstream f(hle_text);
            std::set<std::string> want;
            std::string l;
            while (std::getline(f, l)) {
                if (!l.empty() && l.back() == '\r') l.pop_back();
                size_t a = l.find_first_not_of(" \t\r\n\f\v"), b = l.find_last_not_of(" \t\r\n\f\v");
                if (a == std::string::npos || l[0] == '#') continue;
                want.insert(l.substr(a, b - a + 1));
            }
            for (auto &s : m.nso.syms)
                if (s.shndx && want.count(s.name)) hle[o.base + s.value] = s.name;
        }
    }

    // Partition text into functions; any branch/call target outside its function becomes a new boundary (splitting
    // the containing function) until a fixpoint is reached.
    std::set<uint64_t> start_set(starts.begin(), starts.end());
    for (size_t i = 0; i < m.words.size(); i++) {
        uint32_t w = m.words[i];
        if ((w & 0xFC000000) == 0x94000000) {
            uint64_t t = m.lo + i * 4 + (uint64_t)(sext26(w) * 4);
            if (m.in_text(t)) start_set.insert(t);
        }
    }
    // Code addresses materialized in registers (callbacks, vtables built at runtime): ADR, or ADRP followed shortly by
    // ADD on the same register.
    std::map<int, std::pair<uint64_t, size_t>> adrp_regs;
    for (size_t i = 0; i < m.words.size(); i++) {
        uint32_t w = m.words[i];
        uint64_t pc = m.lo + i * 4;
        if ((w & 0x9F000000) == 0x10000000) {  // ADR
            int64_t imm = (int64_t)((((w >> 5) & 0x7FFFF) << 2) | ((w >> 29) & 3));
            if (imm & (1 << 20)) imm -= 1 << 21;
            if (m.in_text(pc + (uint64_t)imm) && !(game != "la" && table_base_adr(m, i)))
                start_set.insert(pc + (uint64_t)imm);
        } else if ((w & 0x9F000000) == 0x90000000) {  // ADRP
            int64_t imm = (int64_t)((((w >> 5) & 0x7FFFF) << 2) | ((w >> 29) & 3));
            if (imm & (1 << 20)) imm -= 1 << 21;
            adrp_regs[(int)(w & 31)] = {(pc & ~0xFFFull) + (uint64_t)(imm * 4096), i};
        } else if ((w & 0xFFC00000) == 0x91000000) {  // ADD (imm, 64-bit, no shift)
            int rn = (int)((w >> 5) & 31);
            auto it = adrp_regs.find(rn);
            if (it != adrp_regs.end() && i - it->second.second <= 8) {
                uint64_t t = it->second.first + ((w >> 10) & 0xFFF);
                if (m.in_text(t)) start_set.insert(t);
            }
        }
    }
    std::map<std::pair<uint64_t, uint64_t>, Scan> scanned;
    int rounds = 0;
    std::vector<uint64_t> order;
    bool orphans_done = game == "la";
    for (;;) {
        rounds++;
        order.assign(start_set.begin(), start_set.end());
        std::set<uint64_t> fresh;
        for (size_t i = 0; i < order.size(); i++) {
            uint64_t a = order[i], end = i + 1 < order.size() ? order[i + 1] : m.hi;
            auto key = std::make_pair(a, end);
            auto it = scanned.find(key);
            if (it == scanned.end()) {
                r.check_cancel();
                it = scanned.emplace(key, g.scan(a, end)).first;
            }
            for (uint64_t t : it->second.ext)
                if (!start_set.count(t)) fresh.insert(t);
        }
        if (fresh.empty() && !orphans_done) {
            // (another game) an address right after an unconditional branch / return that nothing in its function
            // reaches (no branch, no jump-table case) is a function of its own: EoW calls some only through pointers
            // built at run time - no relocation, ADR or eh_frame entry names them (crashes at main+0x181c250, then at
            // main+0x181c63c: not 16-byte aligned, a function the compiler placed right after a tail call's branch)
            orphans_done = true;
            std::set<uint64_t> labels;
            for (size_t i = 0; i < order.size(); i++) {
                uint64_t a = order[i], end = i + 1 < order.size() ? order[i + 1] : m.hi;
                const Scan &sc = scanned.at({a, end});
                labels.insert(sc.labels.begin(), sc.labels.end());
                bool all = false;
                for (auto &t : sc.tables) all = all || t.second.all;
                if (all)  // (an unresolved table may reach anything in it)
                    for (uint64_t x = a; x < end; x += 4) labels.insert(x);
            }
            for (size_t i = 0; i < m.words.size(); i++) {
                uint32_t w = m.words[i];
                if ((w & 0xFC000000) == 0x14000000 || (w & 0xFFFFFC1F) == 0xD61F0000 || (w & 0xFFFFFC1F) == 0xD65F0000) {
                    uint64_t t = m.lo + (i + 1) * 4;
                    if (i + 1 < m.words.size() && m.words[i + 1] != 0 && m.words[i + 1] != 0xD503201F &&
                        !labels.count(t) && !start_set.count(t))
                        fresh.insert(t);
                }
            }
            r.log("%s: %zu unreferenced functions added", name.c_str(), fresh.size());
        }
        if (fresh.empty()) break;
        start_set.insert(fresh.begin(), fresh.end());
    }
    struct Entry {
        uint64_t end;
        const Scan *scan;
    };
    std::map<uint64_t, Entry> entries;
    for (size_t i = 0; i < order.size(); i++) {
        uint64_t a = order[i], end = i + 1 < order.size() ? order[i + 1] : m.hi;
        entries[a] = {end, &scanned.at({a, end})};
    }
    r.log("%s: %zu boundaries, %zu functions, %d rounds, %s, %lds", name.c_str(), starts.size(), entries.size(), rounds,
          stats_text(m.impl->stats).c_str(), secs());

    fs::path outdir = fs::u8path(o.outdir);
    fs::create_directories(outdir);
    order.clear();
    for (auto &e : entries) order.push_back(e.first);
    if (o.limit > 0 && (size_t)o.limit < order.size()) order.resize((size_t)o.limit);

    struct Rendered {
        uint64_t a;
        std::vector<std::string> lines;
        std::set<uint64_t> refs;
    };
    auto render = [&](uint64_t a) {
        r.check_cancel();
        const Entry &e = entries.at(a);
        Rendered f{a, g.emit_function(a, e.end, e.scan->labels, e.scan->tables, hle), {}};
        f.refs.swap(m.impl->refs);
        return f;
    };

    std::string key = m.nso.build_id.substr(0, 16);
    const SavedBounds *saved = nullptr;
    if (!o.new_chunk_bounds)
        for (auto &b : saved_bounds())
            if (key == b.key) saved = &b;
    if (!saved && !o.new_chunk_bounds) r.log("%s: no saved file cuts for build %s, cutting by size", name.c_str(), key.c_str());

    int nchunks = 0;
    size_t done = 0;
    std::vector<int64_t> firsts;
    auto write_chunk = [&](std::vector<Rendered> &fns) {
        std::string text = "#include \"cpu.h\"\n";
        if (m.lifter.simd_c()) text += "#include \"simd.h\"\n";
        if (o.dyn_base) text += "extern __attribute__((visibility(\"hidden\"))) uint64_t lasgame_gb;\n";
        std::set<uint64_t> refs, here;
        for (auto &f : fns) refs.insert(f.refs.begin(), f.refs.end()), here.insert(f.a);
        for (uint64_t a : refs) text += "void " + fname(a) + "(Cpu *c);\n";
        for (auto &h : hle)
            if (here.count(h.first)) text += "void " + sanitize(h.second) + "(Cpu *c);\n";
        bool first = true;
        for (auto &f : fns)
            for (auto &l : f.lines) {
                if (!first) text += '\n';
                text += l;
                first = false;
            }
        text += '\n';
        firsts.push_back(fns.empty() ? -1 : (int64_t)fns[0].a);
        done += fns.size();
        char fn[64];
        snprintf(fn, sizeof fn, "%s_%03d.c", name.c_str(), nchunks);
        write_if_changed(outdir / fn, text);
        nchunks++;
        // (the start screen's setup reads these for its progress bar: runtime/gamebuild.c)
        r.log("%s: progress %zu/%zu files %d", name.c_str(), done, order.size(), nchunks);
    };

    if (saved) {
        // File k holds the functions from starts[k] up to starts[k + 1] (the first file also anything before
        // starts[0]): a changed function changes only its own file, whatever happens before it.
        std::vector<uint64_t> bstarts;
        for (uint64_t off : saved->offsets) bstarts.push_back(o.base + off);
        size_t k = 0;
        std::vector<Rendered> fns;
        for (uint64_t a : order) {
            size_t ub = (size_t)(std::upper_bound(bstarts.begin(), bstarts.end(), a) - bstarts.begin());
            size_t j = ub > 0 ? ub - 1 : 0;
            while (j > k) {
                write_chunk(fns);
                fns.clear();
                k++;
            }
            fns.push_back(render(a));
        }
        while (k < bstarts.size()) {
            write_chunk(fns);
            fns.clear();
            k++;
        }
    } else {
        // Files of at most `chunk` functions and about `chunk_bytes` of C; a big function gets a file of its own (they
        // compile in parallel).
        size_t ci = 0;
        std::unique_ptr<Rendered> pending;
        while (ci < order.size() || pending) {
            std::vector<Rendered> fns;
            size_t size = 0;
            while ((pending || ci < order.size()) && fns.size() < (size_t)o.chunk && size < (size_t)o.chunk_bytes) {
                Rendered f = pending ? std::move(*pending) : render(order[ci]);
                if (pending) pending.reset();
                else ci++;
                size_t n = 0;
                for (auto &l : f.lines) n += l.size() + 1;
                if (n > (size_t)o.big_fn && !fns.empty()) {
                    pending = std::make_unique<Rendered>(std::move(f));
                    break;
                }
                fns.push_back(std::move(f));
                size += n;
                if (n > (size_t)o.big_fn) break;
            }
            write_chunk(fns);
        }
    }
    if (o.new_chunk_bounds) {
        std::string what = name;
        if (name == "main")
            for (int i = 0; i < GAME_VERSION_COUNT; i++)
                if (version == GAME_VERSIONS[i].key) what += std::string(" ") + GAME_VERSIONS[i].label;
        std::vector<std::pair<std::string, std::pair<std::string, std::vector<uint64_t>>>> all;
        for (auto &b : saved_bounds())
            if (key != b.key) all.push_back({b.key, {b.what, b.offsets}});
        std::vector<uint64_t> offs;
        for (int64_t a : firsts) offs.push_back((uint64_t)a - o.base);
        all.push_back({key, {what, offs}});
        std::sort(all.begin(), all.end());
        std::string text =
            "// Where the generator cuts each module's C into files, keyed by the module's build ID (16 hex digits): "
            "file k holds\n// the functions from offset k (from the module base) up to offset k + 1, so a changed "
            "function changes only its own\n// file. Written by `lasgen --new-chunk-bounds` (do not edit by hand); the "
            "same cuts as tools/chunk_bounds.py, which the\n// Python reference generator reads, until that is "
            "retired.\n\n";
        for (auto &e : all) {
            text += "{\"" + e.first + "\", \"" + e.second.first + "\", {\n";
            auto &v = e.second.second;
            for (size_t i = 0; i < v.size(); i += 8) {
                text += "   ";
                for (size_t j = i; j < v.size() && j < i + 8; j++) text += " 0x" + hexs(v[j]) + ",";
                text += "\n";
            }
            text += "}},\n";
        }
        const char *bf = o.bounds_file ? o.bounds_file : "runtime/gen/chunk_bounds.inc";
        write_if_changed(fs::u8path(bf), text);
        r.log("%s: saved %d file cuts for build %s to %s", name.c_str(), nchunks, key.c_str(), bf);
    }
    for (auto &de : fs::directory_iterator(outdir)) {  // an earlier run's extra chunks
        std::string fn = de.path().filename().u8string();
        if (fn.size() == name.size() + 6 && fn.compare(0, name.size(), name) == 0 && fn[name.size()] == '_' &&
            isdigit((unsigned char)fn[name.size() + 1]) && isdigit((unsigned char)fn[name.size() + 2]) &&
            isdigit((unsigned char)fn[name.size() + 3]) && fn.compare(name.size() + 4, 2, ".c") == 0 &&
            std::stoi(fn.substr(name.size() + 1, 3)) >= nchunks)
            fs::remove(de.path());
    }
    {
        std::string f = "#include \"cpu.h\"\n";
        for (uint64_t a : order) f += "void " + fname(a) + "(Cpu *c);\n";
        f += "const uint64_t " + name + "_fn_addrs[] = {\n";
        for (size_t i = 0; i < order.size(); i++) f += (i ? ",\n" : "") + hx(order[i]);
        f += "};\n";
        f += "const GuestFn " + name + "_fn_ptrs[] = {\n";
        for (size_t i = 0; i < order.size(); i++) f += (i ? ",\n" : "") + fname(order[i]);
        f += "};\n";
        f += cat("const uint64_t ", name, "_fn_count = ", order.size(), ";\n");
        if (o.dyn_base) {  // (in each module's table, weak: main and sdk share one; the table keeps CANON addresses)
            f += "// the guest window's start (--dyn-base): the runtime sets it before any game code runs\n";
            f += "__attribute__((weak, visibility(\"hidden\"))) uint64_t lasgame_gb = " + hx(CANON) + ";\n";
            f += "__attribute__((weak, visibility(\"default\"))) void lasgame_set_guest_base(uint64_t gb) "
                 "{ lasgame_gb = gb; }\n";
        }
        write_if_changed(outdir / (name + "_table.c"), f);
    }
    if (name == "main" && game != "la")
        write_if_changed(outdir / "main_build_id.txt", std::string(ob->build_id) + "\n");
    else if (name == "main")  // (what this code was generated from: the Makefile's game code library id, GAMELIB_BUILD_ID)
        for (int i = 0; i < GAME_VERSION_COUNT; i++)
            if (version == GAME_VERSIONS[i].key)
                write_if_changed(outdir / "main_build_id.txt", std::string(GAME_VERSIONS[i].build_id) + "\n");
    r.log("%s: wrote %d chunks, %lds total", name.c_str(), nchunks, secs());
}

}  // namespace lasgen

extern "C" void lasgen_defaults(LasgenOptions *o) {
    *o = LasgenOptions{};
    o->simd = "asm";
    o->chunk = 1500;
    o->chunk_bytes = 1500000;
    o->big_fn = 100000;
}

extern "C" bool lasgen_run(const LasgenOptions *o, char *why, size_t why_size) {
    try {
        lasgen::run(*o);
        return true;
    } catch (const std::exception &e) {
        if (why && why_size) snprintf(why, why_size, "%s: %s", o->name ? o->name : "lasgen", e.what());
    }
    lasgen::PATCH_ADDRESSES = nullptr;
    return false;
}
