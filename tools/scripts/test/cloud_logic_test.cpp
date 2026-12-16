// Test of launcher\cloud_logic.h: the table of cases, then random play on several PCs with one Drive, checking that
// no save is ever replaced by one that does not contain it, except what the player turned down when asked.
//   clang-cl /std:c++20 /EHsc /O2 /I launcher tools\scripts\test\cloud_logic_test.cpp
#include "cloud_logic.h"
#include <cstdio>
#include <map>
#include <random>
#include <set>
using namespace vestroia::cloud;

static int failed = 0;
static void Check(const char* name, const Decision& d, Action a, Why w = Why::None, const char* with = nullptr)
{
    bool ok = d.action == a && d.why == w && (!with || d.with.rev == with);
    printf("%-52s %s\n", name, ok ? "ok" : "FAILED");
    if (!ok)
        failed++, printf("   got action %d why %d with %s\n", int(d.action), int(d.why), d.with.rev.c_str());
}

int main()
{
    Package a{ "a", "A", {}, "pc1", 0, 1 }, b{ "b", "B", { "a" }, "pc1", 0, 2 }, c{ "c", "C", { "b", "a" }, "pc1", 0, 3 };
    Package x{ "x", "X", { "a" }, "pc2", 0, 3 }, b2{ "b2", "B", { "a" }, "pc2", 0, 3 }, none;
    Check("nothing anywhere", Decide("", none, {}), Action::Nothing);
    Check("first upload", Decide("A", none, {}), Action::Upload);
    Check("equal", Decide("A", a, { a }), Action::InSync);
    Check("changed here", Decide("B", a, { a }), Action::Upload);
    Check("changed there", Decide("A", a, { a, b }), Action::Download, Why::None, "b");
    Check("changed there twice", Decide("A", a, { a, b, c }), Action::Download, Why::None, "c");
    Check("new PC", Decide("", none, { a, b }), Action::Download, Why::None, "b");
    Check("changed on both", Decide("Z", a, { a, b }), Action::Ask, Why::Diverged);
    Check("first login, different saves", Decide("Z", none, { a }), Action::Ask, Why::FirstTime);
    Check("first login, same save", Decide("A", none, { a }), Action::InSync);
    Check("first login, older version here", Decide("A", none, { a, b }), Action::Download, Why::None, "b");
    Check("save gone from this PC", Decide("", b, { a, b }), Action::Ask, Why::LocalMissing);
    Check("two branches in the Drive", Decide("B", b, { a, b, x }), Action::Ask, Why::Diverged);
    Check("two branches, same content", Decide("B", b, { a, b, b2 }), Action::InSync);
    Check("two branches, same content, changed here", Decide("Z", b, { a, b, b2 }), Action::Upload);
    Check("our upload is missing there (late listing)", Decide("B", b, { a }), Action::Upload);
    Check("our upload is missing, changed again here", Decide("C", b, { a }), Action::Upload);
    Check("Drive emptied by the player", Decide("B", b, {}), Action::Upload);
    Check("Drive emptied, no save here", Decide("", b, {}), Action::Nothing);
    Check("older save restored here on purpose", Decide("A", b, { a, b }), Action::Upload);
    Check("old packages pruned, still behind", Decide("A", a, { c }), Action::Download, Why::None, "c");
    Package far{ "q", "Q", {}, "pc2", 0, 9 };
    Check("unrelated package", Decide("A", a, { far }), Action::Ask, Why::Diverged);

    // Random play. The content is the set of sessions it contains; a save may only be replaced without asking by one
    // that has all of its sessions, or lacks only sessions the player turned down in a question.
    std::mt19937 rng(1);
    long syncs = 0, asks = 0, uploads = 0, downloads = 0, races = 0;
    for (int world = 0; world < 3000; world++)
    {
        struct Pc { std::set<int> save; Package base; };
        std::vector<Pc> pcs(2 + rng() % 3);
        std::vector<Package> drive;
        std::map<std::string, std::set<int>> content;
        auto hash = [&](const std::set<int>& s) {
            std::string h;
            for (int v : s)
                h += std::to_string(v) + ",";
            if (!h.empty())
                content[h] = s;
            return h;
        };
        int session = 0, revs = 0, clock = 0;
        std::set<int> refused;
        for (int step = 0; step < 60; step++)
        {
            Pc& pc = pcs[rng() % pcs.size()];
            if (rng() % 2)
                pc.save.insert(++session); // plays
            if (rng() % 4 == 0)
                continue; // offline
            syncs++;
            std::vector<Package> seen = drive;
            if (seen.size() && rng() % 20 == 0)
                seen.pop_back(), races++; // the listing misses the newest package
            std::string local = hash(pc.save);
            Decision d = Decide(local, pc.base, seen);
            auto upload = [&](const std::vector<std::string>& anc) {
                Package p{ "r" + std::to_string(++revs), hash(pc.save), anc, "", 0, ++clock };
                drive.push_back(p);
                pc.base = p;
                uploads++;
            };
            if (d.action == Action::Upload)
                upload(d.ancestors);
            else if (d.action == Action::InSync)
                pc.base = d.with;
            else if (d.action == Action::Download)
            {
                downloads++;
                const std::set<int>& next = content[d.with.hash];
                bool lost = false;
                for (int v : pc.save)
                    lost |= !next.count(v) && !refused.count(v);
                if (lost)
                {
                    failed++;
                    printf("world %d step %d: a save was replaced and lost sessions\n", world, step);
                }
                pc.save = next;
                pc.base = d.with;
            }
            else if (d.action == Action::Ask)
            {
                asks++;
                if (rng() % 3 == 0)
                    continue; // "decide later"
                std::set<int> before = pc.save;
                for (const Package& h : d.heads)
                    before.insert(content[h.hash].begin(), content[h.hash].end());
                if (rng() % 2 && !pc.save.empty())
                    upload(MadeFrom(d.heads, seen));
                else
                {
                    const Package pick = d.heads[rng() % d.heads.size()];
                    pc.save = content[pick.hash];
                    pc.base = pick;
                    if (d.heads.size() > 1)
                        upload(MadeFrom(d.heads, seen));
                }
                for (int v : before)
                    if (!pc.save.count(v))
                        refused.insert(v);
            }
            for (const Package& p : ToPrune(drive))
                std::erase_if(drive, [&](const Package& q) { return q.rev == p.rev; });
            if (drive.size() > 14)
            {
                failed++;
                printf("world %d: %zu packages kept\n", world, drive.size());
            }
        }
        // Everyone syncs, always choosing the newest: all PCs must end up equal.
        for (int round = 0; round < 3; round++)
            for (Pc& pc : pcs)
            {
                Decision d = Decide(hash(pc.save), pc.base, drive);
                if (d.action == Action::Upload)
                {
                    Package p{ "r" + std::to_string(++revs), hash(pc.save), d.ancestors, "", 0, ++clock };
                    drive.push_back(p), pc.base = p;
                }
                else if (d.action == Action::Ask)
                {
                    pc.save = content[d.heads[0].hash], pc.base = d.heads[0];
                    if (d.heads.size() > 1)
                    {
                        Package p{ "r" + std::to_string(++revs), hash(pc.save), MadeFrom(d.heads, drive), "", 0, ++clock };
                        drive.push_back(p), pc.base = p;
                    }
                }
                else if (d.action != Action::Nothing)
                    pc.save = content[d.with.hash], pc.base = d.with;
            }
        for (Pc& pc : pcs)
            if (pc.save != pcs[0].save)
            {
                failed++;
                printf("world %d: the PCs did not end up equal\n", world);
                break;
            }
    }
    printf("random play: %ld syncs, %ld uploads, %ld downloads, %ld questions, %ld late listings\n", syncs, uploads, downloads, asks, races);
    printf(failed ? "%d FAILED\n" : "all ok\n", failed);
    return failed != 0;
}
