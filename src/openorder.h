#pragma once

// Each open gets a tab, even when folder enumeration finishes out of order. An older
// open that finishes late leaves the newer tab playing. Adds target the tab shown
// when requested, or wait for the pending open if there was no player yet.
struct OpenOrder {
    unsigned gen = 0;               // requests to play made
    unsigned played = 0;            // newest completed open
    bool pending = false;           // the latest of them is still being listed

    // a request made now: its number (a play: its own; an add: the play before it)
    unsigned request(bool enqueue) {
        if (!enqueue) {
            ++gen;
            pending = true;
        }
        return gen;
    }

    enum class Then { Do, Background, Drop, Wait };
    Then ready(bool enqueue, unsigned g, bool tab, bool tabThere) {
        if (!enqueue) {
            if (g == gen) pending = false;
            if (g < played) return Then::Background;
            played = g;
            return Then::Do;
        }
        if (tab) return tabThere ? Then::Do : Then::Drop;
        if (pending && g == gen) return Then::Wait;         // after a play still being listed
        return g == gen ? Then::Do : Then::Drop;            // (no player then: one played since)
    }

    // a request to play that comes to nothing (no files): what waits for it may go
    void gone(unsigned g) { if (g == gen) pending = false; }
};
