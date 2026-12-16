// What to do with a save kept on this PC and in the player's Google Drive (cloud.cpp). Pure logic, no I/O, so
// tools\scripts\test\cloud_logic_test.cpp can try every case.
//
// Every upload is a new package that is never overwritten: it has a random revision and the list of the revisions
// it comes from. A save that changed on two PCs from the same starting point shows up as two packages where none
// comes from the other, and only the player can choose.
#pragma once
#include <algorithm>
#include <cstdint>
#include <string>
#include <vector>

namespace vestroia::cloud
{
    constexpr size_t kMaxAncestors = 60; // remembered per package, newest first
    constexpr size_t kKeepPackages = 10; // older ones go to the Drive's trash

    struct Package
    {
        std::string rev;                    // "" = none
        std::string hash;                   // of the save's content
        std::vector<std::string> ancestors; // revisions this one was made from, newest first
        std::string pc;                     // computer name, shown to the player
        int64_t time = 0;                   // when that save was written (unix)
        int64_t created = 0;                // upload order
        std::string fileId;                 // Drive
    };

    enum class Action
    {
        Nothing,  // no save anywhere
        InSync,   // `with`: same content
        Upload,   // `ancestors` for the new package
        Download, // `with`
        Ask       // `heads`: the versions in the Drive, newest first
    };
    enum class Why { None, Diverged, FirstTime, LocalMissing };

    struct Decision
    {
        Action action = Action::Nothing;
        Why why = Why::None;
        Package with;
        std::vector<Package> heads;
        std::vector<std::string> ancestors;
    };

    inline bool Contains(const std::vector<std::string>& list, const std::string& value)
    {
        return std::find(list.begin(), list.end(), value) != list.end();
    }

    // Revisions behind `p`, following the packages that are still there.
    inline std::vector<std::string> Ancestry(const Package& p, const std::vector<Package>& all)
    {
        std::vector<std::string> result = p.ancestors;
        for (size_t i = 0; i < result.size(); i++)
            for (const Package& q : all)
                if (q.rev == result[i])
                    for (const std::string& a : q.ancestors)
                        if (a != p.rev && !Contains(result, a))
                            result.push_back(a);
        return result;
    }

    // Packages nothing else was made from, newest first.
    inline std::vector<Package> Heads(const std::vector<Package>& all)
    {
        std::vector<Package> heads;
        std::vector<std::vector<std::string>> ancestry;
        for (const Package& p : all)
            ancestry.push_back(Ancestry(p, all));
        for (const Package& p : all)
        {
            bool old = false;
            for (size_t i = 0; i < all.size(); i++)
                old |= all[i].rev != p.rev && Contains(ancestry[i], p.rev);
            if (!old)
                heads.push_back(p);
        }
        std::stable_sort(heads.begin(), heads.end(), [](const Package& a, const Package& b) { return a.created > b.created; });
        return heads;
    }

    // Ancestor list of a package made from `from` (their revisions first).
    inline std::vector<std::string> MadeFrom(const std::vector<Package>& from, const std::vector<Package>& all)
    {
        std::vector<std::string> list;
        auto add = [&](const std::string& rev) {
            if (!rev.empty() && list.size() < kMaxAncestors && !Contains(list, rev))
                list.push_back(rev);
        };
        for (const Package& p : from)
            add(p.rev);
        std::vector<std::vector<std::string>> lists;
        size_t longest = 0;
        for (const Package& p : from)
        {
            lists.push_back(Ancestry(p, all));
            longest = std::max(longest, lists.back().size());
        }
        for (size_t i = 0; i < longest; i++)
            for (auto& l : lists)
                if (i < l.size())
                    add(l[i]);
        return list;
    }

    // `local`: hash of the save on this PC ("" = no save). `base`: the package this PC was last equal to (rev "" =
    // never). `remote`: what the Drive has.
    inline Decision Decide(const std::string& local, const Package& base, const std::vector<Package>& remote)
    {
        Decision d;
        d.heads = Heads(remote);
        if (d.heads.empty())
        {
            if (local.empty())
                return d;
            d.action = Action::Upload; // an empty Drive never erases a save
            d.ancestors = MadeFrom({ base }, remote);
            return d;
        }
        auto ask = [&](Why why) {
            d.action = Action::Ask;
            d.why = why;
            return d;
        };
        bool same = true; // several heads with the same content count as one
        for (const Package& h : d.heads)
            same &= h.hash == d.heads[0].hash;
        const Package& head = d.heads[0];
        d.with = head;
        if (!same)
            return ask(local.empty() && !base.rev.empty() ? Why::LocalMissing : Why::Diverged);
        if (local == head.hash)
        {
            d.action = Action::InSync;
            return d;
        }
        if (local.empty())
        {
            if (!base.rev.empty())
                return ask(Why::LocalMissing);
            d.action = Action::Download;
            return d;
        }
        std::vector<std::string> behind;
        bool baseIsHead = false;
        for (const Package& h : d.heads)
        {
            baseIsHead |= !base.rev.empty() && h.rev == base.rev;
            for (const std::string& a : Ancestry(h, remote))
                if (!Contains(behind, a))
                    behind.push_back(a);
        }
        if (base.rev.empty())
        {
            // First time here. An older version of what is in the Drive can move forward; anything else is the player's call.
            for (const Package& p : remote)
                if (p.hash == local && Contains(behind, p.rev))
                {
                    d.action = Action::Download;
                    return d;
                }
            return ask(Why::FirstTime);
        }
        if (baseIsHead)
        {
            d.action = Action::Upload;
            d.ancestors = MadeFrom(d.heads, remote);
            return d;
        }
        if (Contains(behind, base.rev))
        {
            if (local != base.hash)
                return ask(Why::Diverged);
            d.action = Action::Download;
            return d;
        }
        // The Drive does not know the last version of this PC (deleted there, or the listing is late), and what it
        // has is older: send ours again.
        std::vector<std::string> mine = Ancestry(base, remote);
        bool older = true;
        for (const Package& h : d.heads)
            older &= Contains(mine, h.rev);
        if (older)
        {
            d.action = Action::Upload;
            d.ancestors = MadeFrom({ base }, remote);
            return d;
        }
        return ask(Why::Diverged);
    }

    // Packages to put in the trash: the oldest ones beyond kKeepPackages, never a head.
    inline std::vector<Package> ToPrune(std::vector<Package> all)
    {
        std::vector<Package> heads = Heads(all), result;
        std::stable_sort(all.begin(), all.end(), [](const Package& a, const Package& b) { return a.created < b.created; });
        size_t extra = all.size() > kKeepPackages ? all.size() - kKeepPackages : 0;
        for (const Package& p : all)
        {
            if (result.size() >= extra)
                break;
            if (std::none_of(heads.begin(), heads.end(), [&](const Package& h) { return h.rev == p.rev; }))
                result.push_back(p);
        }
        return result;
    }
}
