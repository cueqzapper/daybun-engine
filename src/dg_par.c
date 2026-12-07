// dgcore – Arbeitsteilung auf alle Kerne ohne Warten auf die Helfer.
//
// dg_par_for(n, fn, ctx) ruft fn(i, ctx) für i = 0..n-1 auf. Alle Kerne holen sich die Stücke über einen
// gemeinsamen Zähler. Wacht ein Helfer-Thread zu spät auf (Scheduler, Ausgabe-Thread auf demselben Kern),
// erledigen die anderen einfach alles: Der Aufrufer wartet höchstens auf die Stücke, die Helfer gerade rechnen –
// nie auf das Aufwachen. Feste Hälften (dg_par_run) warteten gemessen bis 26 ms.
// Helfer: Kerne − 1, höchstens PAR_MAX (Miyoo: 1, RG35XX/H700: 3).
//
// Ohne Threads (Web, ein Kern) läuft alles nacheinander im aufrufenden Thread.
#include <SDL2/SDL.h>
#include <stdatomic.h>

#include "dg.h"

enum { ST_IDLE, ST_POSTED, ST_RUNNING, ST_DONE, ST_CANCELLED };
#define PAR_MAX 3

typedef struct {
    SDL_Thread *thread;
    SDL_sem *go, *done;
    atomic_int state;
} par_helper;

static struct {
    int init;             // 0 = nicht versucht, sonst Zahl der Helfer + 1 (1 = kein Helfer)
    par_helper h[PAR_MAX];
    atomic_int next;
    int n;
    void (*fn)(int i, void *ctx);
    void *ctx;
} P;

static void claim_all(void) {
    for (;;) {
        int i = atomic_fetch_add(&P.next, 1);
        if (i >= P.n) return;
        P.fn(i, P.ctx);
    }
}

static int helper_main(void *u) {
    par_helper *h = u;
    for (;;) {
        SDL_SemWait(h->go);
        int expect = ST_POSTED;
        // Nur mitrechnen, wenn die Runde noch offen ist; eine abgesagte Runde ist schon erledigt.
        if (!atomic_compare_exchange_strong(&h->state, &expect, ST_RUNNING)) continue;
        claim_all();
        atomic_store(&h->state, ST_DONE);
        SDL_SemPost(h->done);
    }
    return 0;
}

static void par_init(void) {
    P.init = 1;
    int want = SDL_GetCPUCount() - 1;
    if (want > PAR_MAX) want = PAR_MAX;
    for (int k = 0; k < want; k++) {
        par_helper *h = &P.h[k];
        h->go = SDL_CreateSemaphore(0);
        h->done = SDL_CreateSemaphore(0);
        if (!h->go || !h->done) break;
        atomic_store(&h->state, ST_IDLE);
        h->thread = SDL_CreateThread(helper_main, "dg-par", h);
        if (!h->thread) break;
        P.init++;
    }
}

void dg_par_for(int n, void (*fn)(int i, void *ctx), void *ctx) {
    if (n <= 0) return;
    if (!P.init) par_init();
    if (P.init < 2 || n == 1) {
        for (int i = 0; i < n; i++) fn(i, ctx);
        return;
    }
    const int nh = P.init - 1 < n - 1 ? P.init - 1 : n - 1;   // nie mehr Helfer als Stücke übrig
    P.n = n;
    P.fn = fn;
    P.ctx = ctx;
    atomic_store(&P.next, 0);
    for (int k = 0; k < nh; k++) {
        atomic_store(&P.h[k].state, ST_POSTED);
        SDL_SemPost(P.h[k].go);
    }
    claim_all();
    for (int k = 0; k < nh; k++) {
        int expect = ST_POSTED;
        if (atomic_compare_exchange_strong(&P.h[k].state, &expect, ST_CANCELLED)) continue;  // Helfer kam nicht dazu
        SDL_SemWait(P.h[k].done);  // Helfer rechnet noch sein letztes Stück
    }
}

int dg_par_threads(void) {
    if (!P.init) par_init();
    return P.init;
}
