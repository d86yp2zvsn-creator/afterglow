"""H3 (stand-in only, 2026-12-05): the opt-in rules line `virtue finish exit [<s>]` in core b4cc7a1's dusk_host.cpp.

TEMPORARY STAND-IN, not retail timing. A phase result of phases I-III that the tally DECIDED (header flag 0 =
every entry in state 4: the finish pass, TR 1.6, at most one unflagged player left) leaves the game on PHASE END
waiting for its match result 0xbd; the Host sends one only to a culled console ("virtue cull exit") or after the
final. With this line the console that got such a result (and is not culled: cull exit has those) is handed the
tally's 0xbd <s> s later (default 12 = the final's "0x50, then 0xbd 12 s"). Off unless the line is in the rules.

    python patch_finish_exit.py <core>/src/core/arm/dynarmic/dusk_host.cpp
"""
import sys

p = sys.argv[1]
s = open(p, encoding="utf-8", newline="").read()
crlf = "\r\n" in s   # (the core's sources are CRLF throughout)
assert not crlf or s.count("\r\n") == s.count("\n")
s = s.replace("\r\n", "\n")


def rep(old, new, count=1):
    global s
    assert s.count(old) == count, (s.count(old), old[:90])
    s = s.replace(old, new)


# 1. rules staging
rep('''        CullExit::Options cullexit_line_opts; // "virtue cull exit ..." (dusk_cullexit.h)
''', '''        CullExit::Options cullexit_line_opts; // "virtue cull exit ..." (dusk_cullexit.h)
        double finishexit_line_s = -1; // "virtue finish exit [<s>]" (H3 stand-in; -1 = no line)
''')
# 2. parse (a new virtue word, before "corpsegrant")
rep('''                } else if (word == "corpsegrant") {
                    // dusk_virtue.h Options::corpse_grant: a granted corpse use to every console
''', '''                } else if (word == "finish") {
                    // "virtue finish exit [<s>]" (H3, stand-in only, TEMPORARY STAND-IN): the match
                    // result 0xbd <s> s (default 12) after a decided phase result of phases I-III
                    std::string w;
                    double secs = 12;
                    ok = static_cast<bool>(in >> w) && w == "exit";
                    std::string more;
                    if (ok && in >> more && more[0] != '#') {
                        char* end = nullptr;
                        secs = std::strtod(more.c_str(), &end);
                        ok = *end == '\\0' && secs >= 0 && secs <= 120 && done();
                    }
                    if (ok) {
                        finishexit_line_s = secs;
                    }
                } else if (word == "corpsegrant") {
                    // dusk_virtue.h Options::corpse_grant: a granted corpse use to every console
''')
# 3. apply at the end of the rules load, after cull exit
rep('''            cull_exit = cullexit_line_opts;
            if (cull_exit.exit) {
''', '''            finish_exit_s = finishexit_line_s;
            if (finish_exit_s >= 0) {
                LOG_INFO(Core_ARM,
                         "Dusk host: virtue finish exit (TEMPORARY STAND-IN, H3 stand-in only, not "
                         "retail timing): a console handed a DECIDED phase result in phases I-III "
                         "(every entry in state 4: the finish pass, TR 1.6) and not culled gets the "
                         "tally's match result 0xbd {} s after it",
                         finish_exit_s);
            }
            cull_exit = cullexit_line_opts;
            if (cull_exit.exit) {
''')
# 4. note at the hand-over, right after CullExitNote
rep('''            v_gate.ResultHanded(); // a time-out bit from now on ends this phase (VirtueTap)
            CullExitNote();
''', '''            v_gate.ResultHanded(); // a time-out bit from now on ends this phase (VirtueTap)
            CullExitNote();
            FinishExitNote(*data); // "virtue finish exit" (after the cull exit: a culled console is its)
''')
# 5. the note + tick, after CullExitTick
rep('''    // Mutex held (FinalDeliver): "final outexit now hold" - this console's player is out and its
''', '''    // Mutex held (VirtueResultLocked): "virtue finish exit" (H3 stand-in) - was the phase result just handed
    // a DECIDED one of phases I-III (header flag 0: every entry in state 4, the finish pass)? Then this
    // console's match ends here and it waits for its 0xbd. A culled console is the cull exit's.
    void FinishExitNote(const Bytes& data) {
        if (finish_exit_s < 0 || finish_exit_ms != 0 || cull_exit_ms != 0 || virtue_tables == nullptr ||
            v_results >= virtue_tables->n_mode0) {
            return;
        }
        const auto r = Virtue::Decode50(data);
        if (!r || !r->flag0) {
            return;
        }
        finish_exit_ms = NowMs();
        finish_exit_done = false;
        LOG_INFO(Core_ARM,
                 "Dusk host: virtue finish exit: phase result {} is decided ({} entr{}, every one in state "
                 "4: the finish pass closed the match); this console's match result 0xbd in {} s "
                 "(TEMPORARY STAND-IN, H3 stand-in only: when the original sent it is NOT DETERMINED)",
                 v_results, r->entries.size(), r->entries.size() == 1 ? "y" : "ies", finish_exit_s);
    }

    // Mutex held (OnPoll): "virtue finish exit" - hand the 0xbd when due.
    void FinishExitTick() {
        const long long now_ms = NowMs();
        if (bd_handed.load(std::memory_order_relaxed)) {
            finish_exit_done = true; // handed already (a rule line, the cull exit)
            return;
        }
        if (now_ms < finish_exit_ms + static_cast<long long>(finish_exit_s * 1000.0)) {
            return;
        }
        finish_exit_done = true;
        FinalWithdrawPending({Virtue::MatchType});
        Pending match{Bytes{}, Clock::now()};
        match.virtue = 2; // the tally's match result (its record: exit rank, placement)
        queue[Virtue::MatchType].push_back(std::move(match));
        LOG_INFO(Core_ARM,
                 "Dusk host: virtue finish exit: the match result 0xbd is handed now, {} ms after the "
                 "decided phase result",
                 now_ms - finish_exit_ms);
    }

    // Mutex held (FinalDeliver): "final outexit now hold" - this console's player is out and its
''')
# 6. the tick in OnPoll, after the cull exit's
rep('''        if (virtue_on && cull_exit.exit && cull_exit_ms != 0 && !cull_exit_done) {
            if (!async) {
                CullExitTick(); // "virtue cull exit": this console's player was culled
            } else if (NowMs() >= cull_exit_next_ms) {
                PollLater("poll:cullexit", [this] { // async
                    if (virtue_on && cull_exit.exit && cull_exit_ms != 0 && !cull_exit_done) {
                        CullExitTick();
                    }
                });
            }
        }
''', '''        if (virtue_on && cull_exit.exit && cull_exit_ms != 0 && !cull_exit_done) {
            if (!async) {
                CullExitTick(); // "virtue cull exit": this console's player was culled
            } else if (NowMs() >= cull_exit_next_ms) {
                PollLater("poll:cullexit", [this] { // async
                    if (virtue_on && cull_exit.exit && cull_exit_ms != 0 && !cull_exit_done) {
                        CullExitTick();
                    }
                });
            }
        }
        if (virtue_on && finish_exit_s >= 0 && finish_exit_ms != 0 && !finish_exit_done) {
            if (!async) {
                FinishExitTick(); // "virtue finish exit" (H3 stand-in): a decided phase I-III result
            } else if (NowMs() >= finish_exit_ms + static_cast<long long>(finish_exit_s * 1000.0)) {
                PollLater("poll:finishexit", [this] { // async
                    if (virtue_on && finish_exit_s >= 0 && finish_exit_ms != 0 && !finish_exit_done) {
                        FinishExitTick();
                    }
                });
            }
        }
''')
# 7. per-match reset
rep('''        v_results = 0;
        cull_exit_ms = 0;
        cull_exit_done = false;
''', '''        v_results = 0;
        cull_exit_ms = 0;
        cull_exit_done = false;
        finish_exit_ms = 0;
        finish_exit_done = false;
''')
# 8. members
rep('''    bool cull_exit_done{};           // its 0xbd was queued
''', '''    bool cull_exit_done{};           // its 0xbd was queued
    double finish_exit_s{-1};        // "virtue finish exit [<s>]" (H3 stand-in; -1 = off)
    long long finish_exit_ms{};      // when this console's decided phase I-III result was handed (0 = none)
    bool finish_exit_done{};         // its 0xbd was queued
''')
open(p, "w", encoding="utf-8", newline="").write(s.replace("\n", "\r\n") if crlf else s)
print("ok")
