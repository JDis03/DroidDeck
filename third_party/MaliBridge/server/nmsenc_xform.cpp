// SPDX-License-Identifier: GPL-3.0-or-later
//
// The exact-output rewrite of No Man's Sky's runtime BC texture encoders (GENMIPMAP_FRAG_COMPRESSBC{1,3,4,5,7}): on Mali their
// dynamically indexed private arrays live on the per-thread stack (malioc G720: BC7 3024 B, load/store bound 6470 cycles on the
// longest path) and one 512x1024 encode draw takes 0.6-1.9 s, so a world load holds the GPU for 30-60 s and NMS's watchdog ends
// the game ('HANG' crash ID). Fully unrolling the constant-trip loops (and turning the BC7 partition table lookup into selects and
// the 'continue' loops into structured ifs so they unroll too) lets the arrays live in registers: the same math, bit-identical
// output (lavapipe, 16384 blocks per encoder), 4-6x fewer load/store cycles, and NMS reached its world on a Mali-G720 tablet.
//
// The steps mirror the recipe the modules were proven with (spirv-dis/-as/-opt and two text passes) with the same SPIRV-Tools
// version (v2022.4 ndk-r26c):
//   disassemble (friendly names, indent) -> drop OpLine/OpNoLine, mark every loop Unroll -> assemble (vulkan1.1)
//   -> spirv-opt --loop-unroll --scalar-replacement=0 --ssa-rewrite --ccp --simplify-instructions --eliminate-dead-code-aggressive
//   -> disassemble -> partition tables as selects -> continue-loops restructured -> assemble
//   -> the same passes again -> --strip-debug -> validate.
//
// C2a (vkb_nmsenc_fuse): that output + our transcoder library in one module, so the encode draw writes the native (ASTC/ETC2/EAC)
// block NMS's copy can take straight into the backing: the one store to the location-0 output goes through an imported mb_tx, the
// library (server/bc_spv.h, a Linkage module from bc_decode.comp's transcoder) linked in, validated, no optimizer afterwards. The
// host test (host/nmsenc_test.sh steps 6-9) runs the result on lavapipe against encoder -> BC blocks -> the shipped compute
// transcoder, at both qualities; server_nmsenc.c keeps only a result with the proven fused hash.
#include "nmsenc_xform.h"

#include <spirv-tools/libspirv.h>
#include <spirv-tools/linker.hpp>
#include <spirv-tools/optimizer.hpp>

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <regex>
#include <set>
#include <sstream>
#include <string>
#include <vector>

namespace {

using Words = std::vector<uint32_t>;

bool to_text(const Words &w, std::string *text, std::string *err)
{
    spv_context ctx = spvContextCreate(SPV_ENV_UNIVERSAL_1_6);
    spv_text t = nullptr;
    spv_diagnostic d = nullptr;
    // spirv-dis's defaults: indent + friendly names (and its header comment block)
    spv_result_t r = spvBinaryToText(ctx, w.data(), w.size(), SPV_BINARY_TO_TEXT_OPTION_INDENT | SPV_BINARY_TO_TEXT_OPTION_FRIENDLY_NAMES, &t, &d);
    if (r == SPV_SUCCESS) *text = std::string(t->str, t->length);
    else *err = std::string("disassemble: ") + (d ? d->error : "?");
    spvTextDestroy(t);
    spvDiagnosticDestroy(d);
    spvContextDestroy(ctx);
    return r == SPV_SUCCESS;
}

bool to_binary(const std::string &text, Words *w, std::string *err)
{
    spv_context ctx = spvContextCreate(SPV_ENV_VULKAN_1_1); // spirv-as --target-env vulkan1.1
    spv_binary b = nullptr;
    spv_diagnostic d = nullptr;
    spv_result_t r = spvTextToBinary(ctx, text.data(), text.size(), &b, &d);
    if (r == SPV_SUCCESS) w->assign(b->code, b->code + b->wordCount);
    else *err = std::string("assemble: ") + (d ? d->error : "?");
    spvBinaryDestroy(b);
    spvDiagnosticDestroy(d);
    spvContextDestroy(ctx);
    return r == SPV_SUCCESS;
}

bool optimize(const Words &in, Words *out, const std::vector<std::string> &flags, std::string *err)
{
    spvtools::Optimizer opt(SPV_ENV_UNIVERSAL_1_6); // spirv-opt's default target env
    std::string msgs;
    opt.SetMessageConsumer([&msgs](spv_message_level_t lvl, const char *, const spv_position_t &, const char *m) {
        if (lvl <= SPV_MSG_ERROR) msgs += m, msgs += '\n';
    });
    if (!opt.RegisterPassesFromFlags(flags)) {
        *err = "optimizer flags refused";
        return false;
    }
    spvtools::OptimizerOptions oo; // no validation before each run: the result is validated once at the end (vkb_nmsenc_transform)
    oo.set_run_validator(false);
    if (!opt.Run(in.data(), in.size(), out, oo)) {
        *err = "optimize: " + msgs;
        return false;
    }
    return true;
}

std::vector<std::string> split_lines(const std::string &s)
{
    std::vector<std::string> v;
    size_t a = 0;
    for (;;) {
        size_t b = s.find('\n', a);
        if (b == std::string::npos) {
            v.push_back(s.substr(a));
            break;
        }
        v.push_back(s.substr(a, b - a));
        a = b + 1;
    }
    return v;
}

std::string join_lines(const std::vector<std::string> &v)
{
    std::string s;
    for (size_t i = 0; i < v.size(); i++) {
        if (i) s += '\n';
        s += v[i];
    }
    return s;
}

std::vector<std::string> tokens(const std::string &s)
{
    std::vector<std::string> v;
    std::istringstream in(s);
    std::string t;
    while (in >> t) v.push_back(t);
    return v;
}

// step 1: drop OpLine/OpNoLine; every OpLoopMerge's control becomes Unroll (sed -E 's/(OpLoopMerge %[0-9]+ %[0-9]+) \S+.*/\1 Unroll/')
std::string mark_unroll(const std::string &text)
{
    static const std::regex line_re(R"(^\s*(OpLine|OpNoLine)\b.*)");
    static const std::regex merge_re(R"((OpLoopMerge %[0-9]+ %[0-9]+) \S+.*)");
    std::vector<std::string> out;
    for (auto &l : split_lines(text)) {
        if (std::regex_match(l, line_re)) continue;
        out.push_back(std::regex_replace(l, merge_re, "$1 Unroll", std::regex_constants::format_first_only));
    }
    return join_lines(out);
}

// step 2 (seltable.py): 'OpStore %VAR %TABLE ; %p = OpAccessChain %_ptr_Function_uint %VAR %idx ; %v = OpLoad %uint %p' with TABLE a
// uint[64] constant becomes a 6-level OpSelect tree over the table's constants.
std::string select_tables(const std::string &text)
{
    std::vector<std::string> L = split_lines(text);
    std::set<std::string> have;
    std::map<std::string, std::vector<std::string>> tables;
    static const std::regex def_re(R"(^\s*(%\S+) = (.*))");
    static const std::regex tab_re(R"(^\s*(%\S+) = OpConstantComposite %_arr_uint_uint_64 (.*))");
    for (auto &l : L) {
        std::smatch m;
        if (std::regex_match(l, m, def_re)) have.insert(m[1]);
        if (std::regex_match(l, m, tab_re)) {
            auto e = tokens(m[2]);
            if (e.size() == 64) tables[m[1]] = e;
        }
    }
    if (tables.empty() || !have.count("%bool")) return text;
    // the (var, table) pairs: a store of the table followed by an access chain of that variable
    std::vector<std::pair<std::string, std::string>> pairs;
    static const std::regex store_re(R"(^\s*OpStore (%\S+) (%\S+)\s*$)");
    for (size_t i = 0; i + 1 < L.size(); i++) {
        std::smatch m;
        if (!std::regex_match(L[i], m, store_re) || !tables.count(m[2])) continue;
        std::string v = m[1], t = m[2];
        std::regex ac("^\\s*%\\S+ = OpAccessChain %_ptr_Function_uint " + std::regex_replace(v, std::regex(R"([.^$|()\[\]{}*+?\\])"), "\\$&") + " .*");
        if (std::regex_match(L[i + 1], ac)) {
            std::pair<std::string, std::string> p(v, t);
            bool seen = false;
            for (auto &q : pairs) seen |= q == p;
            if (!seen) pairs.push_back(p);
        }
    }
    unsigned cnt = 0; // one numbering for every pair: the names stay unique
    for (auto &pr : pairs) {
        const std::string &var = pr.first, &table = pr.second;
        const std::vector<std::string> &elems = tables[table];
        std::vector<std::string> add, out;
        auto cnst = [&](unsigned v) {
            std::string n = "%uint_" + std::to_string(v);
            if (!have.count(n)) {
                add.push_back(n + " = OpConstant %uint " + std::to_string(v));
                have.insert(n);
            }
            return n;
        };
        auto fresh = [&]() { return "%seltab_" + std::to_string(++cnt); };
        std::regex st("^\\s*OpStore " + var + " " + table + "\\s*$");
        std::regex ac("^\\s*(%\\S+) = OpAccessChain \\S+ " + var + " (%\\S+)\\s*$");
        for (size_t i = 0; i < L.size();) {
            std::smatch m, n;
            if (std::regex_match(L[i], st) && i + 2 < L.size() && std::regex_match(L[i + 1], m, ac)) {
                std::regex ld("^\\s*(%\\S+) = OpLoad %uint " + std::string(m[1]) + "\\s*$");
                if (std::regex_match(L[i + 2], n, ld)) {
                    std::string idx = m[2], res = n[1];
                    std::vector<std::string> level = elems;
                    for (unsigned bit = 0; bit < 6; bit++) {
                        std::string t = fresh(), c = fresh();
                        out.push_back(t + " = OpBitwiseAnd %uint " + idx + " " + cnst(1u << bit));
                        out.push_back(c + " = OpINotEqual %bool " + t + " " + cnst(0));
                        std::vector<std::string> nxt;
                        for (size_t k = 0; k < level.size(); k += 2) {
                            std::string s = level.size() > 2 ? fresh() : res;
                            out.push_back(s + " = OpSelect %uint " + c + " " + level[k + 1] + " " + level[k]);
                            nxt.push_back(s);
                        }
                        level = nxt;
                    }
                    i += 3;
                    continue;
                }
            }
            out.push_back(L[i]);
            i++;
        }
        static const std::regex tdef_head(R"(^\s*(%\S+) = OpConstantComposite.*)");
        for (size_t j = 0; j < out.size(); j++) {
            std::smatch m;
            if (std::regex_match(out[j], m, tdef_head) && m[1] == table) {
                out.insert(out.begin() + j + 1, add.begin(), add.end());
                break;
            }
        }
        L = out;
    }
    return join_lines(L);
}

// step 3 (nocont.py): a loop body's 'if (c) continue;' (a block K that only branches to the continue target C) becomes a structured
// if whose merge is K; C's phis move into K, the body's other exits to C go to K.
struct Block {
    std::string label;
    size_t start, term; // the OpLabel line, the terminator line (npos while open)
};

/* the line's first and second whitespace-separated words */
static void words2(const std::string &l, std::string *a, std::string *b, std::string *c)
{
    size_t i = l.find_first_not_of(" \t"), j;
    a->clear(), b->clear(), c->clear();
    if (i == std::string::npos) return;
    j = l.find_first_of(" \t", i);
    *a = l.substr(i, j == std::string::npos ? std::string::npos : j - i);
    if (j == std::string::npos) return;
    i = l.find_first_not_of(" \t", j);
    if (i == std::string::npos) return;
    j = l.find_first_of(" \t", i);
    *b = l.substr(i, j == std::string::npos ? std::string::npos : j - i);
    if (j == std::string::npos) return;
    i = l.find_first_not_of(" \t", j);
    if (i == std::string::npos) return;
    j = l.find_first_of(" \t", i);
    *c = l.substr(i, j == std::string::npos ? std::string::npos : j - i);
}

/* the blocks: '%x = OpLabel' lines and each block's first terminator (string tests, as the regexes ^\s*(%\S+) = OpLabel\s*$ and
 * ^\s*(OpBranch|OpBranchConditional|OpSwitch|OpReturn|OpReturnValue|OpKill|OpUnreachable)\b matched) */
std::vector<Block> blocks_of(const std::vector<std::string> &L)
{
    static const char *const terms[] = {"OpBranch", "OpBranchConditional", "OpSwitch", "OpReturn", "OpReturnValue", "OpKill", "OpUnreachable"};
    std::vector<Block> B;
    std::string a, b, c;
    for (size_t i = 0; i < L.size(); i++) {
        words2(L[i], &a, &b, &c);
        if (!a.empty() && a[0] == '%' && b == "=" && c == "OpLabel" && tokens(L[i]).size() == 3) B.push_back({a, i, std::string::npos});
        if (!B.empty() && B.back().term == std::string::npos)
            for (const char *t : terms)
                if (a == t) {
                    B.back().term = i;
                    break;
                }
    }
    return B;
}

bool is_branch_to(const std::string &l, const std::string &target)
{
    auto t = tokens(l);
    return t.size() == 2 && t[0] == "OpBranch" && t[1] == target;
}

std::string restructure_continues(const std::string &text)
{
    std::vector<std::string> L = split_lines(text);
    for (;;) {
        std::vector<Block> B = blocks_of(L);
        std::map<std::string, size_t> lab;
        for (size_t i = 0; i < B.size(); i++) lab[B[i].label] = i;
        bool changed = false;
        for (auto &b : B) {
            if (b.term == std::string::npos || b.term == 0) continue;
            auto hdr = tokens(L[b.term - 1]);
            if (hdr.size() < 4 || hdr[0] != "OpLoopMerge") continue;
            std::string C = hdr[2];
            if (!lab.count(C)) continue;
            const Block &cb = B[lab[C]];
            std::vector<Block> body;
            for (auto &x : B)
                if (x.start > b.start && x.start < cb.start) body.push_back(x);
            std::string K;
            for (auto &x : body)
                if (x.term == x.start + 1 && is_branch_to(L[x.term], C)) {
                    K = x.label;
                    break;
                }
            if (K.empty()) continue;
            const Block *sel = nullptr;
            for (auto &x : body) {
                auto t = tokens(L[x.term]);
                if (t.size() >= 4 && t[0] == "OpBranchConditional" && (t[2] == K || t[3] == K) && x.term > 0 &&
                    tokens(L[x.term - 1]).size() >= 2 && tokens(L[x.term - 1])[0] == "OpSelectionMerge") {
                    sel = &x;
                    break;
                }
            }
            if (!sel) continue;
            std::string S = tokens(L[sel->term - 1])[1];
            if (S == K) continue;
            std::vector<const Block *> exits;
            for (auto &x : body)
                if (x.label != K && is_branch_to(L[x.term], C)) exits.push_back(&x);
            std::set<std::string> preds{K};
            for (auto *x : exits) preds.insert(x->label);
            std::vector<size_t> phis;
            static const std::regex phi_re(R"(^\s*%\S+ = OpPhi .*)");
            for (size_t j = cb.start + 1; j < L.size() && std::regex_match(L[j], phi_re); j++) phis.push_back(j);
            bool ok = !exits.empty();
            for (size_t p : phis) {
                auto t = tokens(L[p]); // %r = OpPhi %type v1 p1 v2 p2 ...
                for (size_t k = 5; k < t.size(); k += 2)
                    if (!preds.count(t[k])) ok = false;
            }
            if (!ok) continue;
            // 1) the selection merges at K
            {
                auto t = tokens(L[sel->term - 1]);
                size_t pos = L[sel->term - 1].find("OpSelectionMerge " + t[1]);
                L[sel->term - 1].replace(pos, std::string("OpSelectionMerge " + t[1]).size(), "OpSelectionMerge " + K);
            }
            // 2) the body's exits branch to K
            for (auto *x : exits) {
                size_t pos = L[x->term].find("OpBranch " + C);
                L[x->term].replace(pos, std::string("OpBranch " + C).size(), "OpBranch " + K);
            }
            // 3) C's phis move into K, their incoming edge from K now from the selection block
            std::vector<std::string> moved;
            for (size_t p : phis) {
                std::string l = L[p];
                bool ends = l.size() >= K.size() && l.compare(l.size() - K.size(), K.size(), K) == 0;
                if (ends || l.find(" " + K + " ") != std::string::npos) {
                    // python: str.replace(' K', ' sel') replaces every occurrence
                    std::string from = " " + K, to = " " + sel->label, r;
                    size_t a = 0, f;
                    while ((f = l.find(from, a)) != std::string::npos) {
                        r += l.substr(a, f - a) + to;
                        a = f + from.size();
                    }
                    r += l.substr(a);
                    l = r;
                }
                moved.push_back(l);
            }
            for (auto it = phis.rbegin(); it != phis.rend(); ++it) L.erase(L.begin() + *it);
            for (auto &x : blocks_of(L))
                if (x.label == K) {
                    L.insert(L.begin() + x.start + 1, moved.begin(), moved.end());
                    break;
                }
            changed = true;
            break;
        }
        if (!changed) break;
    }
    return join_lines(L);
}

// C2a: the encoder side of the link (host/mbtx_splice.py's edit, on the stripped rewrite: the output is found by its decorations)
bool splice_mb_tx(const std::string &text, unsigned out_words, std::string *res, std::string *err)
{
    std::vector<std::string> L = split_lines(text);
    std::set<std::string> loc0;
    std::map<std::string, std::string> defs; // %id -> the rest of its line after '='
    for (auto &l : L) {
        auto t = tokens(l);
        if (t.size() == 4 && t[0] == "OpDecorate" && t[2] == "Location" && t[3] == "0") loc0.insert(t[1]);
        if (t.size() >= 3 && t[1] == "=") {
            size_t eq = l.find(" = ");
            defs[t[0]] = l.substr(eq + 3);
        }
    }
    if (defs.count("%mb_tx") || defs.count("%mb_tx_in")) return *err = "the module already names mb_tx", false;
    std::string out_var, vec;
    int outs = 0;
    for (auto &d : defs) {
        auto t = tokens(d.second); // OpVariable %ptr Output
        if (t.size() == 3 && t[0] == "OpVariable" && t[2] == "Output" && loc0.count(d.first)) {
            auto p = tokens(defs[t[1]]); // OpTypePointer Output %vec
            if (p.size() == 3 && p[0] == "OpTypePointer") out_var = d.first, vec = p[2], outs++;
        }
    }
    if (outs != 1) return *err = "not one location-0 output (" + std::to_string(outs) + ")", false;
    {
        auto v = tokens(defs[vec]); // OpTypeVector %uint N
        auto u = v.size() == 3 ? tokens(defs[v[1]]) : std::vector<std::string>();
        if (v.size() != 3 || v[0] != "OpTypeVector" || v[2] != std::to_string(out_words) || u.size() != 3 || u[0] != "OpTypeInt" || u[1] != "32" || u[2] != "0")
            return *err = "the output is not a uvec" + std::to_string(out_words), false;
    }
    std::vector<size_t> stores;
    for (size_t i = 0; i < L.size(); i++) {
        auto t = tokens(L[i]);
        if (t.size() == 3 && t[0] == "OpStore" && t[1] == out_var) stores.push_back(i);
    }
    if (stores.size() != 1) return *err = std::to_string(stores.size()) + " stores to the output, not one", false;
    // existing types are reused (SPIR-V allows no second declaration of the same non-aggregate type)
    std::string pfn, fnty;
    for (auto &d : defs) {
        auto t = tokens(d.second);
        if (t.size() == 3 && t[0] == "OpTypePointer" && t[1] == "Function" && t[2] == vec) pfn = d.first;
    }
    std::vector<std::string> decl;
    if (pfn.empty()) pfn = "%mb_tx_pfn", decl.push_back(pfn + " = OpTypePointer Function " + vec);
    for (auto &d : defs) {
        auto t = tokens(d.second);
        if (t.size() == 3 && t[0] == "OpTypeFunction" && t[1] == vec && t[2] == pfn) fnty = d.first;
    }
    if (fnty.empty()) fnty = "%mb_tx_fn", decl.push_back(fnty + " = OpTypeFunction " + vec + " " + pfn);
    decl.push_back("%mb_tx = OpFunction " + vec + " None " + fnty);
    decl.push_back("%mb_tx_p = OpFunctionParameter " + pfn);
    decl.push_back("OpFunctionEnd");
    size_t s = stores[0];
    std::string val = tokens(L[s])[2];
    L[s] = "OpStore %mb_tx_in " + val;
    L.insert(L.begin() + s + 1, {"%mb_tx_r = OpFunctionCall " + vec + " %mb_tx %mb_tx_in", "OpStore " + out_var + " %mb_tx_r"});
    // the variable leads the first block of the function holding the store
    size_t f = std::string::npos, lab = std::string::npos;
    for (size_t k = 0; k < s; k++) {
        auto t = tokens(L[k]);
        if (t.size() >= 3 && t[1] == "=" && t[2] == "OpFunction") f = k, lab = std::string::npos;
        if (f != std::string::npos && lab == std::string::npos && t.size() == 3 && t[1] == "=" && t[2] == "OpLabel") lab = k;
    }
    if (lab == std::string::npos) return *err = "no function block before the store", false;
    L.insert(L.begin() + lab + 1, "%mb_tx_in = OpVariable " + pfn + " Function");
    // declarations before the first function; Linkage capability; the import decoration
    size_t first_fn = std::string::npos, cap = std::string::npos, deco = std::string::npos;
    for (size_t k = 0; k < L.size(); k++) {
        auto t = tokens(L[k]);
        if (first_fn == std::string::npos && t.size() >= 3 && t[1] == "=" && t[2] == "OpFunction") first_fn = k;
        if (cap == std::string::npos && t.size() == 2 && t[0] == "OpCapability" && t[1] == "Shader") cap = k;
        if (deco == std::string::npos && !t.empty() && t[0] == "OpDecorate") deco = k;
    }
    if (first_fn == std::string::npos || cap == std::string::npos || deco == std::string::npos) return *err = "no function / Shader capability / decoration", false;
    L.insert(L.begin() + first_fn, decl.begin(), decl.end());
    L.insert(L.begin() + deco, "OpDecorate %mb_tx LinkageAttributes \"mb_tx\" Import");
    L.insert(L.begin() + cap + 1, "OpCapability Linkage");
    *res = join_lines(L);
    return true;
}

} // namespace

extern "C" int vkb_nmsenc_fuse(const uint32_t *enc, size_t enc_bytes, const uint32_t *lib, size_t lib_bytes, unsigned out_words, uint32_t **out,
                               size_t *out_bytes, char *err, size_t errn)
{
    std::string e, text, spliced;
    Words w(enc, enc + enc_bytes / 4), a, linked;
    auto fail = [&](std::string why) {
        while (!why.empty() && (why.back() == '\n' || why.back() == ' ')) why.pop_back();
        for (auto &ch : why)
            if (ch == '\n') ch = ';';
        if (err && errn) snprintf(err, errn, "%s", why.c_str());
        return -1;
    };
    if (out_words != 2 && out_words != 4) return fail("out_words");
    if (!to_text(w, &text, &e)) return fail(e);
    if (!splice_mb_tx(text, out_words, &spliced, &e)) return fail("splice: " + e);
    if (!to_binary(spliced, &a, &e)) return fail(e);
    {
        spvtools::Context ctx(SPV_ENV_VULKAN_1_1); // spirv-link --target-env vulkan1.1
        std::string msgs;
        ctx.SetMessageConsumer([&msgs](spv_message_level_t lvl, const char *, const spv_position_t &, const char *m) {
            if (lvl <= SPV_MSG_ERROR) msgs += m, msgs += '\n';
        });
        std::vector<Words> mods = {a, Words(lib, lib + lib_bytes / 4)};
        if (spvtools::Link(ctx, mods, &linked) != SPV_SUCCESS) return fail("link: " + msgs);
    }
    {
        spv_context ctx = spvContextCreate(SPV_ENV_VULKAN_1_1);
        spv_const_binary_t bin = {linked.data(), linked.size()};
        spv_diagnostic d = nullptr;
        spv_result_t r = spvValidate(ctx, &bin, &d);
        std::string why = r == SPV_SUCCESS ? "" : std::string("validate: ") + (d ? d->error : "?");
        spvDiagnosticDestroy(d);
        spvContextDestroy(ctx);
        if (r != SPV_SUCCESS) return fail(why);
    }
    uint32_t *o = (uint32_t *)malloc(linked.size() * 4);
    if (!o) return fail("out of memory");
    memcpy(o, linked.data(), linked.size() * 4);
    *out = o;
    *out_bytes = linked.size() * 4;
    return 0;
}

extern "C" int vkb_nmsenc_transform(const uint32_t *code, size_t bytes, uint32_t **out, size_t *out_bytes, char *err, size_t errn)
{
    std::string e;
    Words w(code, code + bytes / 4), a, b;
    std::string text;
    auto fail = [&](std::string why) {
        while (!why.empty() && (why.back() == '\n' || why.back() == ' ')) why.pop_back();
        for (auto &ch : why)
            if (ch == '\n') ch = ';';
        if (err && errn) snprintf(err, errn, "%s", why.c_str());
        return -1;
    };
    if (!to_text(w, &text, &e)) return fail(e);
    if (!to_binary(mark_unroll(text), &a, &e)) return fail(e);
    /* the passes the result needs, not -O's whole list: the same modules on malioc (stack, arithmetic, load/store) and bit-identical
     * output, 4-6x less optimizer time (a phone's first NMS world load waited ~17 s in total for the 5 with -O twice) */
    static const std::vector<std::string> passes = {"--loop-unroll", "--scalar-replacement=0", "--ssa-rewrite", "--ccp",
                                                    "--simplify-instructions", "--eliminate-dead-code-aggressive"};
    if (!optimize(a, &b, passes, &e)) return fail(e);
    if (!to_text(b, &text, &e)) return fail(e);
    text = restructure_continues(select_tables(text));
    if (!to_binary(text, &a, &e)) return fail(e);
    if (!optimize(a, &b, passes, &e)) return fail(e);
    if (!optimize(b, &a, {"--strip-debug"}, &e)) return fail(e);
    {
        spv_context ctx = spvContextCreate(SPV_ENV_UNIVERSAL_1_6);
        spv_const_binary_t bin = {a.data(), a.size()};
        spv_diagnostic d = nullptr;
        spv_result_t r = spvValidate(ctx, &bin, &d);
        std::string why = r == SPV_SUCCESS ? "" : std::string("validate: ") + (d ? d->error : "?");
        spvDiagnosticDestroy(d);
        spvContextDestroy(ctx);
        if (r != SPV_SUCCESS) return fail(why);
    }
    uint32_t *o = (uint32_t *)malloc(a.size() * 4);
    if (!o) return fail("out of memory");
    memcpy(o, a.data(), a.size() * 4);
    *out = o;
    *out_bytes = a.size() * 4;
    return 0;
}

extern "C" int vkb_nmsenc_freeze(const uint32_t *code, size_t bytes, uint32_t q, uint32_t **out, size_t *out_bytes, char *err, size_t errn)
{
    std::string e;
    Words w(code, code + bytes / 4), o;
    std::vector<std::string> flags = {"--set-spec-const-default-value=0:" + std::to_string(q), "--freeze-spec-const"};
    if (!optimize(w, &o, flags, &e)) {
        if (err && errn) snprintf(err, errn, "%s", e.c_str());
        return -1;
    }
    uint32_t *r = (uint32_t *)malloc(o.size() * 4);
    if (!r) return -1;
    memcpy(r, o.data(), o.size() * 4);
    *out = r;
    *out_bytes = o.size() * 4;
    return 0;
}
