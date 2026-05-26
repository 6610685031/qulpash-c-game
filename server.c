/*
 * Quiplash-style Game Server
 * Compile: gcc -o server server.c -lpthread
 * Run:     ./server [port]    (default port 5555)
 *
 * Players connect, get prompts, submit funny answers,
 * vote on each other's answers, and earn points.
 */

#include <stdio.h>
#include <stdlib.h>
#include <stdarg.h>
#include <string.h>
#include <unistd.h>
#include <errno.h>
#include <time.h>
#include <sys/types.h>
#include <sys/socket.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include <stdint.h>
#include <pthread.h>
#include <ifaddrs.h>
#include <net/if.h>

#define DEFAULT_PORT      5555
#define MAX_PLAYERS       8
#define MIN_PLAYERS       3     /* need at least 3 to play */
#define MAX_NAME          32
#define MAX_ANSWER        200
#define MAX_PROMPT        200
#define BUF_SIZE          1024
#define ROUNDS_PER_GAME   3
#define VOTE_POINTS       100

/* ---------- Message protocol ----------
 * All messages are newline-terminated text:  TAG|payload\n
 * Server -> Client tags:
 *   WELCOME|<msg>
 *   NAME_OK
 *   NAME_BAD|<reason>
 *   LOBBY|<count>/<max> waiting...
 *   INFO|<text>
 *   PROMPT|<id>|<prompt text>
 *   WAIT|<text>
 *   VOTE|<promptId>|<prompt>|<answerA>|<answerB>
 *   RESULT|<text>
 *   SCORES|<name:score,name:score,...>
 *   GAMEOVER|<winner name>
 *   PING
 *
 * Client -> Server tags:
 *   NAME|<name>
 *   ANSWER|<promptId>|<text>
 *   VOTE|<promptId>|<A or B>
 *   QUIT
 */

typedef enum {
    PSTATE_CONNECTING,   /* socket open, no name yet */
    PSTATE_LOBBY,        /* named, waiting for game */
    PSTATE_PLAYING,
    PSTATE_DEAD
} PlayerState;

typedef struct {
    int  fd;
    char name[MAX_NAME];
    PlayerState state;
    char inbuf[BUF_SIZE];
    int  inlen;
    int  score;
    /* per-round answer storage; index = prompt index this round */
    char answer1[MAX_ANSWER];
    char answer2[MAX_ANSWER];
    int  answered1;
    int  answered2;
    /* voting: which answers each player voted on, to prevent double-vote */
    int  voted[MAX_PLAYERS * 2];
    pthread_t thread;
    int  has_thread;
} Player;

/* A "matchup" in a round: a prompt with two players assigned to answer it */
typedef struct {
    int  promptId;          /* unique id this game */
    char prompt[MAX_PROMPT];
    int  playerA;           /* index into players[] */
    int  playerB;
    char answerA[MAX_ANSWER];
    char answerB[MAX_ANSWER];
    int  hasA, hasB;
    int  votesA, votesB;
    int  votingDone;
} Matchup;

/* Built-in prompt library. Add as many as you like. */
static const char *PROMPT_LIBRARY[] = {
    "The worst thing to hear from your barber mid-haircut",
    "A terrible name for a new perfume",
    "A bad reason to call in sick to work",
    "The most disappointing thing to find in a treasure chest",
    "A weird rule at your dream job",
    "An honest slogan for Monday mornings",
    "The wrong thing to whisper at a wedding",
    "A bad subject line for a job application email",
    "Something a vampire would post on a dating profile",
    "The worst possible souvenir from a vacation",
    "A terrible superpower to have",
    "An unusual item to bring to a job interview",
    "What you'd find in a haunted vending machine",
    "A bad name for a self-help book",
    "The most embarrassing thing to shout in a quiet library",
    "A terrible motto for an airline",
    "An odd reason to be late to your own wedding",
    "Something you should never microwave",
    "A bad gift for your boss",
    "What aliens would judge humans for the most",
    "The worst possible last words",
    "A weird thing to find in your grandma's fridge",
    "An honest title for a cooking show that goes wrong",
    "The wrong thing to say on a first date",
    "A bad name for a new energy drink",
    "What you would NOT want a fortune teller to say",
    "An animal that would make a horrible therapist",
    "A terrible Halloween costume for a toddler",
    "Something you'd regret tattooing on your forehead",
    "An unusual item to keep in your glove compartment"
};
static const int PROMPT_LIBRARY_SIZE =
    sizeof(PROMPT_LIBRARY) / sizeof(PROMPT_LIBRARY[0]);

/* ---------- Globals ---------- */
static Player players[MAX_PLAYERS];
static int    nplayers = 0;
static int    nextPromptId = 1;
static Matchup matchups[MAX_PLAYERS];   /* at most nplayers matchups per round */
static int    nmatchups = 0;

/* ---------- Threading ---------- */
static pthread_mutex_t game_mutex = PTHREAD_MUTEX_INITIALIZER;
static volatile int    server_running = 1;
static int             listenfd = -1;
static time_t          phase_started = 0;
static int             phase_timeout = 0;
static int             force_advance = 0;

/* ---------- Helpers ---------- */

static void print_local_ips(int port) {
    struct ifaddrs *ifap, *ifa;
    printf("\n=== QUIPLASH SERVER ===\n");
    printf("Listening on port %d\n", port);
    printf("Tell players to connect from the same Wi-Fi using one of these IPs:\n");
    if (getifaddrs(&ifap) == 0) {
        for (ifa = ifap; ifa; ifa = ifa->ifa_next) {
            if (!ifa->ifa_addr) continue;
            if (ifa->ifa_addr->sa_family != AF_INET) continue;
            if (!(ifa->ifa_flags & IFF_UP)) continue;
            struct sockaddr_in *sa = (struct sockaddr_in *)ifa->ifa_addr;
            char ip[INET_ADDRSTRLEN];
            inet_ntop(AF_INET, &sa->sin_addr, ip, sizeof(ip));
            if (strcmp(ip, "127.0.0.1") == 0) continue;
            printf("   ./client %s %d   (interface %s)\n",
                   ip, port, ifa->ifa_name);
        }
        freeifaddrs(ifap);
    }
    printf("=======================\n\n");
}

/* set_nonblock removed: using blocking sockets with pthreads */

/* Send a full line to a player. Adds newline. Best-effort. */
static void send_line(Player *p, const char *fmt, ...) {
    if (p->state == PSTATE_DEAD || p->fd < 0) return;
    char buf[BUF_SIZE];
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(buf, sizeof(buf) - 2, fmt, ap);
    va_end(ap);
    if (n < 0) return;
    if (n > (int)sizeof(buf) - 2) n = sizeof(buf) - 2;
    buf[n] = '\n';
    buf[n + 1] = '\0';
    ssize_t total = 0, len = n + 1;
    while (total < len) {
        ssize_t w = send(p->fd, buf + total, len - total, MSG_NOSIGNAL | MSG_DONTWAIT);
        if (w < 0) {
            if (errno == EAGAIN || errno == EWOULDBLOCK) {
                /* drop write rather than block */
                break;
            }
            p->state = PSTATE_DEAD;
            return;
        }
        total += w;
    }
}

static void broadcast(const char *fmt, ...) {
    char buf[BUF_SIZE];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    for (int i = 0; i < nplayers; i++) {
        if (players[i].state == PSTATE_LOBBY || players[i].state == PSTATE_PLAYING) {
            send_line(&players[i], "%s", buf);
        }
    }
}

static int active_player_count(void) {
    int c = 0;
    for (int i = 0; i < nplayers; i++)
        if (players[i].state == PSTATE_LOBBY || players[i].state == PSTATE_PLAYING)
            c++;
    return c;
}

static void remove_dead_players(void) {
    /* Don't compact the array; player threads hold indices.
     * Just close fds and leave slots marked DEAD for reuse. */
    for (int i = 0; i < nplayers; i++) {
        if (players[i].state == PSTATE_DEAD && players[i].fd >= 0) {
            close(players[i].fd);
            players[i].fd = -1;
        }
    }
}

/* Find a free slot in the players array (reuse DEAD slots). */
static int find_free_slot(void) {
    for (int i = 0; i < nplayers; i++) {
        if (players[i].state == PSTATE_DEAD && players[i].fd < 0) {
            /* Join the old thread for this slot before reuse */
            if (players[i].has_thread) {
                pthread_join(players[i].thread, NULL);
                players[i].has_thread = 0;
            }
            return i;
        }
    }
    if (nplayers < MAX_PLAYERS) return nplayers++;
    return -1;
}

/* Trim leading/trailing whitespace in place */
static void trim(char *s) {
    int n = strlen(s);
    while (n > 0 && (s[n-1] == ' ' || s[n-1] == '\t' || s[n-1] == '\r' || s[n-1] == '\n'))
        s[--n] = '\0';
    int i = 0;
    while (s[i] == ' ' || s[i] == '\t') i++;
    if (i) memmove(s, s + i, strlen(s + i) + 1);
}

/* ---------- Game flow ----------
 * Phases (driven by main loop):
 *   LOBBY:    wait until host presses ENTER on server console to start
 *   ROUND:    build matchups, send prompts, collect answers
 *   VOTING:   for each matchup, send to non-participants, collect votes
 *   SCORING:  show round results
 *   Repeat for ROUNDS_PER_GAME, then GAMEOVER.
 */

typedef enum {
    PHASE_LOBBY,
    PHASE_ANSWERING,
    PHASE_VOTING,
    PHASE_SCORING,
    PHASE_GAMEOVER
} GamePhase;

static GamePhase phase = PHASE_LOBBY;
static int current_round = 0;
static int current_voting_idx = 0;  /* which matchup we are voting on */

/* Shuffle helper */
static void shuffle_ints(int *a, int n) {
    for (int i = n - 1; i > 0; i--) {
        int j = rand() % (i + 1);
        int t = a[i]; a[i] = a[j]; a[j] = t;
    }
}

/* Build matchups so every player answers exactly 2 prompts per round,
 * and each prompt is answered by exactly 2 different players.
 * We do this by making a cyclic pairing: player i pairs with player (i+1)%n
 * on prompt i. That gives n prompts, each player appears in exactly 2.
 */
static void build_matchups(void) {
    /* compact list of indices of active players */
    int idx[MAX_PLAYERS];
    int k = 0;
    for (int i = 0; i < nplayers; i++) {
        if (players[i].state == PSTATE_LOBBY || players[i].state == PSTATE_PLAYING) {
            idx[k++] = i;
            players[i].state = PSTATE_PLAYING;
            players[i].answered1 = 0;
            players[i].answered2 = 0;
            players[i].answer1[0] = '\0';
            players[i].answer2[0] = '\0';
            memset(players[i].voted, 0, sizeof(players[i].voted));
        }
    }
    shuffle_ints(idx, k);

    nmatchups = k;
    /* pick k distinct prompts */
    int pool[256];
    int pcount = PROMPT_LIBRARY_SIZE;
    for (int i = 0; i < pcount; i++) pool[i] = i;
    shuffle_ints(pool, pcount);

    for (int i = 0; i < k; i++) {
        matchups[i].promptId = nextPromptId++;
        strncpy(matchups[i].prompt,
                PROMPT_LIBRARY[pool[i % pcount]],
                MAX_PROMPT - 1);
        matchups[i].prompt[MAX_PROMPT - 1] = '\0';
        matchups[i].playerA = idx[i];
        matchups[i].playerB = idx[(i + 1) % k];
        matchups[i].answerA[0] = '\0';
        matchups[i].answerB[0] = '\0';
        matchups[i].hasA = 0;
        matchups[i].hasB = 0;
        matchups[i].votesA = 0;
        matchups[i].votesB = 0;
        matchups[i].votingDone = 0;
    }
}

/* Find which slot (1 or 2) this prompt is for this player */
static int player_slot_for_prompt(int playerIdx, int promptId, int *outMatchup, int *outSide) {
    for (int i = 0; i < nmatchups; i++) {
        if (matchups[i].promptId == promptId) {
            if (matchups[i].playerA == playerIdx) {
                *outMatchup = i; *outSide = 0; return 1;
            }
            if (matchups[i].playerB == playerIdx) {
                *outMatchup = i; *outSide = 1; return 1;
            }
        }
    }
    return 0;
}

static void send_prompts_to_players(void) {
    /* Each player gets exactly 2 prompts (since they appear in 2 matchups). */
    for (int i = 0; i < nmatchups; i++) {
        Matchup *m = &matchups[i];
        send_line(&players[m->playerA], "PROMPT|%d|%s", m->promptId, m->prompt);
        send_line(&players[m->playerB], "PROMPT|%d|%s", m->promptId, m->prompt);
    }
    broadcast("INFO|Round %d: write your funniest answers!", current_round);
}

static int all_answers_in(void) {
    for (int i = 0; i < nmatchups; i++) {
        Matchup *m = &matchups[i];
        if (players[m->playerA].state == PSTATE_PLAYING && !m->hasA) return 0;
        if (players[m->playerB].state == PSTATE_PLAYING && !m->hasB) return 0;
    }
    return 1;
}

/* Fill in blanks for disconnected/silent players so the round can proceed */
static void fill_missing_answers(void) {
    for (int i = 0; i < nmatchups; i++) {
        Matchup *m = &matchups[i];
        if (!m->hasA) { strcpy(m->answerA, "[no answer]"); m->hasA = 1; }
        if (!m->hasB) { strcpy(m->answerB, "[no answer]"); m->hasB = 1; }
    }
}

static void start_voting_phase(void) {
    phase = PHASE_VOTING;
    current_voting_idx = 0;
    fill_missing_answers();
}

static void send_current_vote(void) {
    if (current_voting_idx >= nmatchups) return;
    Matchup *m = &matchups[current_voting_idx];

    /* Randomize display order so position doesn't bias votes */
    int swap = rand() % 2;
    const char *sideA = swap ? m->answerB : m->answerA;
    const char *sideB = swap ? m->answerA : m->answerB;
    /* Tag which is which so we can score correctly on incoming vote.
     * We store the swap flag inside matchup->votingDone temporarily and
     * reset it after tallying. */

    for (int i = 0; i < nplayers; i++) {
        Player *p = &players[i];
        if (p->state != PSTATE_PLAYING) continue;
        if (i == m->playerA || i == m->playerB) {
            send_line(p, "WAIT|Your prompt is up for voting: \"%s\"", m->prompt);
        } else {
            send_line(p, "VOTE|%d|%s|%s|%s",
                      m->promptId, m->prompt, sideA, sideB);
        }
    }
    /* Stash swap flag inside matchup using a free int: reuse votingDone briefly? No,
     * we'll keep a parallel static array. Re-store: */
    m->votingDone = swap; /* reuse temporarily; reset to 0 after tally */
}

static int all_voters_voted(int midx) {
    Matchup *m = &matchups[midx];
    int expected = 0, got = 0;
    for (int i = 0; i < nplayers; i++) {
        if (players[i].state != PSTATE_PLAYING) continue;
        if (i == m->playerA || i == m->playerB) continue;
        expected++;
        if (players[i].voted[midx]) got++;
    }
    return got >= expected;
}

static void tally_current_vote(void) {
    Matchup *m = &matchups[current_voting_idx];
    int swap = m->votingDone;
    m->votingDone = 1;

    /* Award points. Tie => split. */
    int total = m->votesA + m->votesB;
    if (total == 0) {
        broadcast("RESULT|Nobody voted on \"%s\" :( ", m->prompt);
    } else {
        Player *pa = &players[m->playerA];
        Player *pb = &players[m->playerB];
        int pointsA = (m->votesA * VOTE_POINTS * current_round) / 1; /* round multiplier */
        int pointsB = (m->votesB * VOTE_POINTS * current_round) / 1;
        pa->score += pointsA;
        pb->score += pointsB;

        broadcast("RESULT|Prompt: %s", m->prompt);
        broadcast("RESULT|  %s answered: \"%s\"  (%d vote%s, +%d)",
                  pa->name, m->answerA,
                  m->votesA, m->votesA == 1 ? "" : "s", pointsA);
        broadcast("RESULT|  %s answered: \"%s\"  (%d vote%s, +%d)",
                  pb->name, m->answerB,
                  m->votesB, m->votesB == 1 ? "" : "s", pointsB);
        (void)swap;
    }
}

static void send_scoreboard(void) {
    char buf[BUF_SIZE];
    int pos = snprintf(buf, sizeof(buf), "SCORES|");
    for (int i = 0; i < nplayers; i++) {
        if (players[i].state == PSTATE_DEAD) continue;
        pos += snprintf(buf + pos, sizeof(buf) - pos,
                        "%s%s:%d",
                        (i == 0 ? "" : ","),
                        players[i].name,
                        players[i].score);
        if (pos >= (int)sizeof(buf) - 1) break;
    }
    broadcast("%s", buf);
}

static void announce_winner(void) {
    int bestIdx = -1, bestScore = -1;
    for (int i = 0; i < nplayers; i++) {
        if (players[i].state == PSTATE_DEAD) continue;
        if (players[i].score > bestScore) {
            bestScore = players[i].score;
            bestIdx = i;
        }
    }
    if (bestIdx >= 0) {
        broadcast("GAMEOVER|%s wins with %d points!",
                  players[bestIdx].name, players[bestIdx].score);
    } else {
        broadcast("GAMEOVER|No winner");
    }
}

/* ---------- Incoming message handling ---------- */

static void handle_line(int pi, char *line) {
    Player *p = &players[pi];
    trim(line);
    if (line[0] == '\0') return;

    if (strncmp(line, "NAME|", 5) == 0) {
        if (p->state != PSTATE_CONNECTING) {
            send_line(p, "NAME_BAD|Already named");
            return;
        }
        char *nm = line + 5;
        trim(nm);
        if (strlen(nm) == 0 || strlen(nm) >= MAX_NAME) {
            send_line(p, "NAME_BAD|Bad length");
            return;
        }
        /* Sanitize: replace '|' which breaks our protocol */
        for (char *c = nm; *c; c++) if (*c == '|') *c = '_';
        /* Check uniqueness */
        for (int j = 0; j < nplayers; j++) {
            if (j == pi) continue;
            if (players[j].state != PSTATE_DEAD &&
                strcmp(players[j].name, nm) == 0) {
                send_line(p, "NAME_BAD|Name taken");
                return;
            }
        }
        strncpy(p->name, nm, MAX_NAME - 1);
        p->name[MAX_NAME - 1] = '\0';
        p->state = PSTATE_LOBBY;
        send_line(p, "NAME_OK");
        send_line(p, "INFO|Welcome %s! Waiting for host to start...", p->name);
        printf("[+] %s joined (%d/%d)\n", p->name, active_player_count(), MAX_PLAYERS);
        broadcast("LOBBY|%d players in lobby. Host starts when ready.",
                  active_player_count());
        return;
    }

    if (strncmp(line, "ANSWER|", 7) == 0) {
        if (phase != PHASE_ANSWERING || p->state != PSTATE_PLAYING) {
            send_line(p, "INFO|Not accepting answers right now.");
            return;
        }
        char *rest = line + 7;
        char *pipe = strchr(rest, '|');
        if (!pipe) { send_line(p, "INFO|Bad ANSWER format"); return; }
        *pipe = '\0';
        int pid = atoi(rest);
        char *text = pipe + 1;
        trim(text);
        if (strlen(text) == 0) {
            send_line(p, "INFO|Empty answer rejected. Try again.");
            return;
        }
        for (char *c = text; *c; c++) if (*c == '|') *c = '/';
        if (strlen(text) >= MAX_ANSWER) text[MAX_ANSWER - 1] = '\0';

        int mi, side;
        if (!player_slot_for_prompt(pi, pid, &mi, &side)) {
            send_line(p, "INFO|That prompt isn't yours.");
            return;
        }
        Matchup *m = &matchups[mi];
        if (side == 0) {
            if (m->hasA) { send_line(p, "INFO|Already submitted that one."); return; }
            strncpy(m->answerA, text, MAX_ANSWER - 1);
            m->answerA[MAX_ANSWER - 1] = '\0';
            m->hasA = 1;
        } else {
            if (m->hasB) { send_line(p, "INFO|Already submitted that one."); return; }
            strncpy(m->answerB, text, MAX_ANSWER - 1);
            m->answerB[MAX_ANSWER - 1] = '\0';
            m->hasB = 1;
        }
        /* Count submissions for this player */
        int subs = 0;
        for (int i = 0; i < nmatchups; i++) {
            if (matchups[i].playerA == pi && matchups[i].hasA) subs++;
            if (matchups[i].playerB == pi && matchups[i].hasB) subs++;
        }
        send_line(p, "INFO|Got it. (%d/2 submitted)", subs);
        if (subs >= 2) send_line(p, "WAIT|Waiting for other players to finish...");
        return;
    }

    if (strncmp(line, "VOTE|", 5) == 0) {
        if (phase != PHASE_VOTING) {
            send_line(p, "INFO|Not voting time.");
            return;
        }
        char *rest = line + 5;
        char *pipe = strchr(rest, '|');
        if (!pipe) { send_line(p, "INFO|Bad VOTE format"); return; }
        *pipe = '\0';
        int pid = atoi(rest);
        char choice = (pipe[1] == 'A' || pipe[1] == 'a') ? 'A' :
                      (pipe[1] == 'B' || pipe[1] == 'b') ? 'B' : '?';
        if (choice == '?') { send_line(p, "INFO|Vote A or B"); return; }
        if (current_voting_idx >= nmatchups ||
            matchups[current_voting_idx].promptId != pid) {
            send_line(p, "INFO|That vote is no longer open.");
            return;
        }
        Matchup *m = &matchups[current_voting_idx];
        if (pi == m->playerA || pi == m->playerB) {
            send_line(p, "INFO|You can't vote on your own prompt.");
            return;
        }
        if (p->voted[current_voting_idx]) {
            send_line(p, "INFO|Already voted.");
            return;
        }
        /* swap flag stored in m->votingDone earlier */
        int swap = m->votingDone;
        /* Voter saw: sideA = swap ? answerB : answerA
         *            sideB = swap ? answerA : answerB
         * They voted 'A' or 'B' meaning the displayed side. Map back: */
        if (choice == 'A') {
            if (swap) m->votesB++; else m->votesA++;
        } else {
            if (swap) m->votesA++; else m->votesB++;
        }
        p->voted[current_voting_idx] = 1;
        send_line(p, "INFO|Vote recorded.");
        return;
    }

    if (strncmp(line, "QUIT", 4) == 0) {
        p->state = PSTATE_DEAD;
        return;
    }

    send_line(p, "INFO|Unknown command.");
}

/* ---------- Player thread ---------- */
/* Each connected player gets its own thread that blocks on recv(). */
static void *player_thread(void *arg) {
    int pi = (int)(intptr_t)arg;

    while (server_running) {
        char tmp[BUF_SIZE];
        ssize_t n = recv(players[pi].fd, tmp, sizeof(tmp), 0);
        if (n <= 0) {
            if (n < 0 && errno == EINTR) continue;
            pthread_mutex_lock(&game_mutex);
            printf("[-] %s disconnected\n",
                   players[pi].name[0] ? players[pi].name : "(unnamed)");
            players[pi].state = PSTATE_DEAD;
            if (players[pi].fd >= 0) {
                close(players[pi].fd);
                players[pi].fd = -1;
            }
            pthread_mutex_unlock(&game_mutex);
            return NULL;
        }
        /* Parse received bytes into newline-delimited messages */
        for (ssize_t i = 0; i < n; i++) {
            char c = tmp[i];
            if (c == '\r') continue;
            if (c == '\n') {
                players[pi].inbuf[players[pi].inlen] = '\0';
                pthread_mutex_lock(&game_mutex);
                handle_line(pi, players[pi].inbuf);
                /* Check if handle_line marked player dead (e.g., QUIT) */
                if (players[pi].state == PSTATE_DEAD) {
                    if (players[pi].fd >= 0) {
                        close(players[pi].fd);
                        players[pi].fd = -1;
                    }
                    pthread_mutex_unlock(&game_mutex);
                    return NULL;
                }
                pthread_mutex_unlock(&game_mutex);
                players[pi].inlen = 0;
            } else {
                if (players[pi].inlen < BUF_SIZE - 1) {
                    players[pi].inbuf[players[pi].inlen++] = c;
                } else {
                    players[pi].inlen = 0; /* overflow: drop */
                }
            }
        }
    }
    return NULL;
}

/* ---------- Stdin thread ---------- */
/* Reads host console commands (start game, quit, force advance). */
static void *stdin_thread(void *arg) {
    (void)arg;
    char line[64];

    while (server_running) {
        /* Cancellation is enabled here; read() is a cancellation point */
        ssize_t cn = read(STDIN_FILENO, line, sizeof(line) - 1);
        if (cn <= 0) {
            if (cn < 0 && errno == EINTR) continue;
            break;
        }
        line[cn] = '\0';
        trim(line);

        /* Disable cancellation while holding the mutex */
        int oldstate;
        pthread_setcancelstate(PTHREAD_CANCEL_DISABLE, &oldstate);
        pthread_mutex_lock(&game_mutex);

        if (line[0] == '\0') {
            if (phase == PHASE_LOBBY) {
                if (active_player_count() < MIN_PLAYERS) {
                    printf("Need at least %d players to start (have %d).\n",
                           MIN_PLAYERS, active_player_count());
                } else {
                    printf("Starting game with %d players!\n", active_player_count());
                    phase = PHASE_ANSWERING;
                    current_round = 1;
                    build_matchups();
                    send_prompts_to_players();
                    phase_started = time(NULL);
                    phase_timeout = 75; /* 75s to write answers */
                }
            }
            pthread_mutex_unlock(&game_mutex);
            pthread_setcancelstate(oldstate, NULL);
            continue;
        }

        if (line[0] == 'q' || line[0] == 'Q') {
            broadcast("INFO|Host ended the server. Goodbye!");
            server_running = 0;
            /* Unblock accept() and all player recv() calls */
            shutdown(listenfd, SHUT_RDWR);
            for (int i = 0; i < nplayers; i++) {
                if (players[i].fd >= 0)
                    shutdown(players[i].fd, SHUT_RDWR);
            }
            pthread_mutex_unlock(&game_mutex);
            pthread_setcancelstate(oldstate, NULL);
            return NULL;
        }
        if (phase == PHASE_LOBBY) {
            if (active_player_count() < MIN_PLAYERS) {
                printf("Need at least %d players to start (have %d).\n",
                       MIN_PLAYERS, active_player_count());
            } else {
                printf("Starting game with %d players!\n", active_player_count());
                phase = PHASE_ANSWERING;
                current_round = 1;
                build_matchups();
                send_prompts_to_players();
                phase_started = time(NULL);
                phase_timeout = 75; /* 75s to write answers */
            }
        } else if (line[0] == 'n' || line[0] == 'N') {
            force_advance = 1;
            printf("[host] forcing phase advance\n");
        }

        pthread_mutex_unlock(&game_mutex);
        pthread_setcancelstate(oldstate, NULL);
    }
    return NULL;
}

/* ---------- Phase progression thread ---------- */
/* Checks game-phase timers every second and advances the game state. */
static void *phase_thread_func(void *arg) {
    (void)arg;

    while (server_running) {
        sleep(1);
        if (!server_running) break;

        pthread_mutex_lock(&game_mutex);

        time_t now = time(NULL);
        int time_up = force_advance ||
                      (phase_timeout > 0 && phase_started > 0 &&
                       now - phase_started >= phase_timeout);
        force_advance = 0;

        if (phase == PHASE_ANSWERING) {
            if (all_answers_in() || time_up) {
                broadcast("INFO|Time's up! Voting begins...");
                start_voting_phase();
                send_current_vote();
                phase_started = now;
                phase_timeout = 30;
            }
        } else if (phase == PHASE_VOTING) {
            int done = (current_voting_idx >= nmatchups) ||
                       all_voters_voted(current_voting_idx) ||
                       time_up;
            if (done && current_voting_idx < nmatchups) {
                tally_current_vote();
                current_voting_idx++;
                if (current_voting_idx < nmatchups) {
                    send_current_vote();
                    phase_started = now;
                    phase_timeout = 30;
                } else {
                    send_scoreboard();
                    phase = PHASE_SCORING;
                    phase_started = now;
                    phase_timeout = 6; /* brief pause */
                }
            }
        } else if (phase == PHASE_SCORING) {
            if (time_up) {
                if (current_round >= ROUNDS_PER_GAME) {
                    announce_winner();
                    phase = PHASE_GAMEOVER;
                    phase_started = now;
                    phase_timeout = 5;
                } else {
                    current_round++;
                    broadcast("INFO|--- Round %d ---", current_round);
                    build_matchups();
                    send_prompts_to_players();
                    phase = PHASE_ANSWERING;
                    phase_started = now;
                    phase_timeout = 75;
                }
            }
        } else if (phase == PHASE_GAMEOVER) {
            if (time_up) {
                broadcast("INFO|Thanks for playing! Server shutting down.");
                server_running = 0;
                shutdown(listenfd, SHUT_RDWR);
                for (int i = 0; i < nplayers; i++) {
                    if (players[i].fd >= 0)
                        shutdown(players[i].fd, SHUT_RDWR);
                }
                pthread_mutex_unlock(&game_mutex);
                return NULL;
            }
        }

        remove_dead_players();
        pthread_mutex_unlock(&game_mutex);
    }
    return NULL;
}

/* ---------- Main ---------- */

int main(int argc, char **argv) {
    setvbuf(stdout, NULL, _IOLBF, 0);
    int port = DEFAULT_PORT;
    if (argc >= 2) port = atoi(argv[1]);
    srand((unsigned)time(NULL));

    listenfd = socket(AF_INET, SOCK_STREAM, 0);
    if (listenfd < 0) { perror("socket"); return 1; }
    int yes = 1;
    setsockopt(listenfd, SOL_SOCKET, SO_REUSEADDR, &yes, sizeof(yes));

    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_ANY);
    addr.sin_port = htons(port);
    if (bind(listenfd, (struct sockaddr*)&addr, sizeof(addr)) < 0) {
        perror("bind"); return 1;
    }
    if (listen(listenfd, 8) < 0) { perror("listen"); return 1; }

    print_local_ips(port);
    printf("Press ENTER on this console to start the game once at least %d players have joined.\n",
           MIN_PLAYERS);
    printf("(You can also type 'q' + ENTER to quit, or 'n' + ENTER to skip to next round phase.)\n\n");

    /* Spawn the stdin (host commands) thread */
    pthread_t stdin_tid;
    pthread_create(&stdin_tid, NULL, stdin_thread, NULL);

    /* Spawn the phase-progression timer thread */
    pthread_t phase_tid;
    pthread_create(&phase_tid, NULL, phase_thread_func, NULL);

    /* Main loop: accept new connections and spawn a thread per player */
    while (server_running) {
        struct sockaddr_in cli;
        socklen_t cl = sizeof(cli);
        int cfd = accept(listenfd, (struct sockaddr*)&cli, &cl);
        if (cfd < 0) {
            if (errno == EINTR) continue;
            if (!server_running) break; /* shutdown triggered */
            perror("accept");
            break;
        }

        pthread_mutex_lock(&game_mutex);
        int slot = find_free_slot();
        if (slot < 0) {
            const char *msg = "INFO|Game full, sorry!\n";
            send(cfd, msg, strlen(msg), MSG_NOSIGNAL);
            close(cfd);
        } else {
            Player *p = &players[slot];
            memset(p, 0, sizeof(*p));
            p->fd = cfd;
            p->state = PSTATE_CONNECTING;
            p->has_thread = 1;
            send_line(p, "WELCOME|Send NAME|yourname to join.");
            pthread_create(&p->thread, NULL, player_thread,
                           (void *)(intptr_t)slot);
        }
        pthread_mutex_unlock(&game_mutex);
    }

    /* --- Shutdown --- */
    server_running = 0;

    /* Cancel stdin thread (may be blocking on read) */
    pthread_cancel(stdin_tid);
    pthread_join(stdin_tid, NULL);

    /* Phase thread will exit within ~1s via server_running check */
    pthread_join(phase_tid, NULL);

    /* Shutdown all remaining player sockets to unblock recv() */
    pthread_mutex_lock(&game_mutex);
    for (int i = 0; i < nplayers; i++) {
        if (players[i].fd >= 0)
            shutdown(players[i].fd, SHUT_RDWR);
    }
    pthread_mutex_unlock(&game_mutex);

    /* Join all player threads */
    for (int i = 0; i < nplayers; i++) {
        if (players[i].has_thread)
            pthread_join(players[i].thread, NULL);
        if (players[i].fd >= 0)
            close(players[i].fd);
    }

    close(listenfd);
    printf("Server stopped.\n");
    return 0;
}
