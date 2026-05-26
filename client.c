/*
 * Quiplash-style Game Client
 * Compile: gcc -o client client.c
 * Run:     ./client <server-ip> [port]    (default port 5555)
 *
 * Type your name when prompted, then write/vote when the server asks.
 */

#include <stdio.h>
#include <stdlib.h>
#include <stdarg.h>
#include <string.h>
#include <unistd.h>
#include <errno.h>
#include <sys/types.h>
#include <sys/socket.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include <sys/select.h>
#include <fcntl.h>

#define DEFAULT_PORT 5555
#define BUF_SIZE     1024
#define MAX_NAME     32

/* ANSI colors for a little flair. Disabled automatically if not a TTY. */
static int useColor = 0;
#define C_RESET  (useColor ? "\033[0m"   : "")
#define C_BOLD   (useColor ? "\033[1m"   : "")
#define C_DIM    (useColor ? "\033[2m"   : "")
#define C_RED    (useColor ? "\033[31m"  : "")
#define C_GREEN  (useColor ? "\033[32m"  : "")
#define C_YELLOW (useColor ? "\033[33m"  : "")
#define C_BLUE   (useColor ? "\033[34m"  : "")
#define C_MAG    (useColor ? "\033[35m"  : "")
#define C_CYAN   (useColor ? "\033[36m"  : "")

static int sockfd = -1;
static int currentPromptId = -1;       /* prompt awaiting an answer */
static int currentVotePromptId = -1;   /* prompt awaiting a vote */
static int answerCount = 0;            /* how many of the 2 answers submitted */
static char myName[MAX_NAME] = "";
static int  named = 0;

/* Queue of prompts received while another is being answered.
 * Each player gets 2 prompts per round, so a small queue is enough. */
#define PROMPT_QUEUE_SIZE 4
static int  pqIds[PROMPT_QUEUE_SIZE];
static char pqTexts[PROMPT_QUEUE_SIZE][BUF_SIZE];
static int  pqCount = 0;

static void pq_push(int id, const char *text) {
    if (pqCount >= PROMPT_QUEUE_SIZE) return;
    pqIds[pqCount] = id;
    strncpy(pqTexts[pqCount], text, BUF_SIZE - 1);
    pqTexts[pqCount][BUF_SIZE - 1] = '\0';
    pqCount++;
}
static int pq_pop(int *outId, char *outText, int outLen) {
    if (pqCount == 0) return 0;
    *outId = pqIds[0];
    strncpy(outText, pqTexts[0], outLen - 1);
    outText[outLen - 1] = '\0';
    for (int i = 1; i < pqCount; i++) {
        pqIds[i - 1] = pqIds[i];
        memcpy(pqTexts[i - 1], pqTexts[i], BUF_SIZE);
    }
    pqCount--;
    return 1;
}

static void send_raw(const char *s) {
    if (sockfd < 0) return;
    size_t len = strlen(s);
    ssize_t total = 0;
    while (total < (ssize_t)len) {
        ssize_t w = send(sockfd, s + total, len - total, 0);
        if (w < 0) {
            if (errno == EINTR) continue;
            return;
        }
        total += w;
    }
}

static void send_linef(const char *fmt, ...) {
    char buf[BUF_SIZE];
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(buf, sizeof(buf) - 2, fmt, ap);
    va_end(ap);
    if (n < 0) return;
    if (n > (int)sizeof(buf) - 2) n = sizeof(buf) - 2;
    buf[n] = '\n';
    buf[n + 1] = '\0';
    send_raw(buf);
}

static void trim(char *s) {
    int n = strlen(s);
    while (n > 0 && (s[n-1] == ' ' || s[n-1] == '\t' || s[n-1] == '\r' || s[n-1] == '\n'))
        s[--n] = '\0';
    int i = 0;
    while (s[i] == ' ' || s[i] == '\t') i++;
    if (i) memmove(s, s + i, strlen(s + i) + 1);
}

static void show_prompt_indicator(void) {
    /* Re-print whatever input-line cue is appropriate */
    if (!named) {
        printf("%sEnter your name>%s ", C_BOLD, C_RESET);
    } else if (currentPromptId >= 0) {
        printf("%sYour answer>%s ", C_GREEN, C_RESET);
    } else if (currentVotePromptId >= 0) {
        printf("%sVote (A or B)>%s ", C_YELLOW, C_RESET);
    } else {
        printf("%s>%s ", C_DIM, C_RESET);
    }
    fflush(stdout);
}

/* ---------- Handlers for server messages ---------- */

static void handle_server_line(char *line) {
    /* Clear the current input-prompt line so output looks clean.
     * Carriage return + ANSI erase-to-end-of-line. */
    printf("\r\033[K");

    if (strncmp(line, "WELCOME|", 8) == 0) {
        printf("%s%s%s\n", C_CYAN, line + 8, C_RESET);
        if (named) {
            /* reconnect? re-send name */
            send_linef("NAME|%s", myName);
        }
    } else if (strncmp(line, "NAME_OK", 7) == 0) {
        named = 1;
        printf("%s✓ Name accepted: %s%s\n", C_GREEN, myName, C_RESET);
    } else if (strncmp(line, "NAME_BAD|", 9) == 0) {
        printf("%s✗ Name rejected: %s%s\n", C_RED, line + 9, C_RESET);
        named = 0;
        myName[0] = '\0';
    } else if (strncmp(line, "LOBBY|", 6) == 0) {
        printf("%s[lobby] %s%s\n", C_DIM, line + 6, C_RESET);
    } else if (strncmp(line, "INFO|", 5) == 0) {
        printf("%s%s%s\n", C_BLUE, line + 5, C_RESET);
    } else if (strncmp(line, "WAIT|", 5) == 0) {
        printf("%s⏳ %s%s\n", C_DIM, line + 5, C_RESET);
    } else if (strncmp(line, "PROMPT|", 7) == 0) {
        char *rest = line + 7;
        char *pipe = strchr(rest, '|');
        if (!pipe) return;
        *pipe = '\0';
        int pid = atoi(rest);
        char *text = pipe + 1;
        if (currentPromptId == -1) {
            currentPromptId = pid;
            answerCount = 0;
            printf("\n%s━━━ PROMPT ━━━%s\n", C_MAG, C_RESET);
            printf("%s%s%s\n", C_BOLD, text, C_RESET);
            printf("%s(type your funniest answer and press enter)%s\n",
                   C_DIM, C_RESET);
        } else if (currentPromptId == pid) {
            /* duplicate — ignore */
        } else {
            pq_push(pid, text);
            printf("%s(another prompt queued — you'll see it after this one)%s\n",
                   C_DIM, C_RESET);
        }
    } else if (strncmp(line, "VOTE|", 5) == 0) {
        /* VOTE|<promptId>|<prompt>|<answerA>|<answerB> */
        char *p1 = line + 5;
        char *p2 = strchr(p1, '|'); if (!p2) return; *p2 = '\0';
        char *p3 = strchr(p2 + 1, '|'); if (!p3) return; *p3 = '\0';
        char *p4 = strchr(p3 + 1, '|'); if (!p4) return; *p4 = '\0';
        int pid = atoi(p1);
        char *prompt = p2 + 1;
        char *ansA = p3 + 1;
        char *ansB = p4 + 1;
        currentVotePromptId = pid;
        printf("\n%s━━━ VOTE ━━━%s\n", C_YELLOW, C_RESET);
        printf("%sPrompt:%s %s\n", C_BOLD, C_RESET, prompt);
        printf("  %sA)%s %s\n", C_BOLD, C_RESET, ansA);
        printf("  %sB)%s %s\n", C_BOLD, C_RESET, ansB);
        printf("%s(type A or B and press enter)%s\n", C_DIM, C_RESET);
    } else if (strncmp(line, "RESULT|", 7) == 0) {
        printf("%s%s%s\n", C_CYAN, line + 7, C_RESET);
        currentVotePromptId = -1;
    } else if (strncmp(line, "SCORES|", 7) == 0) {
        printf("\n%s━━━ SCOREBOARD ━━━%s\n", C_MAG, C_RESET);
        char *list = line + 7;
        char *tok = strtok(list, ",");
        while (tok) {
            char *colon = strrchr(tok, ':');
            if (colon) {
                *colon = '\0';
                printf("  %s%-20s%s %s%s pts%s\n",
                       C_BOLD, tok, C_RESET,
                       C_GREEN, colon + 1, C_RESET);
            }
            tok = strtok(NULL, ",");
        }
        printf("\n");
    } else if (strncmp(line, "GAMEOVER|", 9) == 0) {
        printf("\n%s🏆 GAME OVER: %s%s\n\n", C_YELLOW, line + 9, C_RESET);
    } else if (strncmp(line, "PING", 4) == 0) {
        /* server keepalive; ignore */
    } else {
        printf("%s%s%s\n", C_DIM, line, C_RESET);
    }
    show_prompt_indicator();
}

/* Pull whatever is on the socket, split on newlines */
static int read_from_server(void) {
    static char buf[BUF_SIZE];
    static int  len = 0;
    char tmp[BUF_SIZE];
    ssize_t n = recv(sockfd, tmp, sizeof(tmp), 0);
    if (n <= 0) {
        if (n == 0) {
            printf("\n%sServer closed connection.%s\n", C_RED, C_RESET);
        } else {
            perror("\nrecv");
        }
        return 0;
    }
    for (ssize_t i = 0; i < n; i++) {
        char c = tmp[i];
        if (c == '\r') continue;
        if (c == '\n') {
            buf[len] = '\0';
            handle_server_line(buf);
            len = 0;
        } else {
            if (len < BUF_SIZE - 1) buf[len++] = c;
            else len = 0;
        }
    }
    return 1;
}

/* ---------- Stdin handling ---------- */

static void handle_user_line(char *line) {
    trim(line);
    if (line[0] == '\0') { show_prompt_indicator(); return; }

    if (strcmp(line, "/quit") == 0 || strcmp(line, "/q") == 0) {
        send_linef("QUIT");
        printf("Goodbye!\n");
        exit(0);
    }

    if (!named) {
        if (strlen(line) >= MAX_NAME) {
            printf("%sName too long (max %d).%s\n", C_RED, MAX_NAME - 1, C_RESET);
            show_prompt_indicator();
            return;
        }
        strncpy(myName, line, MAX_NAME - 1);
        myName[MAX_NAME - 1] = '\0';
        send_linef("NAME|%s", myName);
        return;
    }

    if (currentVotePromptId >= 0) {
        char c = line[0];
        if (c == 'a' || c == 'A') {
            send_linef("VOTE|%d|A", currentVotePromptId);
            currentVotePromptId = -1;
        } else if (c == 'b' || c == 'B') {
            send_linef("VOTE|%d|B", currentVotePromptId);
            currentVotePromptId = -1;
        } else {
            printf("%sPlease type A or B.%s\n", C_RED, C_RESET);
            show_prompt_indicator();
            return;
        }
        printf("%sVote sent.%s\n", C_GREEN, C_RESET);
        show_prompt_indicator();
        return;
    }

    if (currentPromptId >= 0) {
        send_linef("ANSWER|%d|%s", currentPromptId, line);
        answerCount++;
        currentPromptId = -1;
        /* If another prompt was queued, surface it now. */
        int qid;
        char qtext[BUF_SIZE];
        if (pq_pop(&qid, qtext, sizeof(qtext))) {
            currentPromptId = qid;
            printf("\n%s━━━ NEXT PROMPT ━━━%s\n", C_MAG, C_RESET);
            printf("%s%s%s\n", C_BOLD, qtext, C_RESET);
            printf("%s(type your funniest answer and press enter)%s\n",
                   C_DIM, C_RESET);
        }
        show_prompt_indicator();
        return;
    }

    /* Otherwise it's idle chatter -- discard quietly */
    printf("%s(nothing to do right now)%s\n", C_DIM, C_RESET);
    show_prompt_indicator();
}

static int read_from_stdin(void) {
    static char buf[BUF_SIZE];
    static int  len = 0;
    char tmp[BUF_SIZE];
    ssize_t n = read(STDIN_FILENO, tmp, sizeof(tmp));
    if (n <= 0) return 0;
    for (ssize_t i = 0; i < n; i++) {
        char c = tmp[i];
        if (c == '\r') continue;
        if (c == '\n') {
            buf[len] = '\0';
            handle_user_line(buf);
            len = 0;
        } else {
            if (len < BUF_SIZE - 1) buf[len++] = c;
            else len = 0;
        }
    }
    return 1;
}

/* ---------- Main ---------- */

int main(int argc, char **argv) {
    setvbuf(stdout, NULL, _IOLBF, 0);
    if (argc < 2) {
        fprintf(stderr,
            "Usage: %s <server-ip> [port]\n"
            "Example: %s 192.168.1.42 5555\n",
            argv[0], argv[0]);
        return 1;
    }
    const char *host = argv[1];
    int port = (argc >= 3) ? atoi(argv[2]) : DEFAULT_PORT;

    if (isatty(STDOUT_FILENO)) useColor = 1;

    sockfd = socket(AF_INET, SOCK_STREAM, 0);
    if (sockfd < 0) { perror("socket"); return 1; }

    struct sockaddr_in srv;
    memset(&srv, 0, sizeof(srv));
    srv.sin_family = AF_INET;
    srv.sin_port = htons(port);
    if (inet_pton(AF_INET, host, &srv.sin_addr) != 1) {
        fprintf(stderr, "Invalid IP: %s\n", host);
        return 1;
    }
    printf("%sConnecting to %s:%d ...%s\n", C_DIM, host, port, C_RESET);
    if (connect(sockfd, (struct sockaddr*)&srv, sizeof(srv)) < 0) {
        perror("connect");
        return 1;
    }
    printf("%s✓ Connected!%s  (type /quit to leave)\n", C_GREEN, C_RESET);
    show_prompt_indicator();

    while (1) {
        fd_set rfds;
        FD_ZERO(&rfds);
        FD_SET(sockfd, &rfds);
        FD_SET(STDIN_FILENO, &rfds);
        int maxfd = sockfd > STDIN_FILENO ? sockfd : STDIN_FILENO;
        int r = select(maxfd + 1, &rfds, NULL, NULL, NULL);
        if (r < 0) {
            if (errno == EINTR) continue;
            perror("select"); break;
        }
        if (FD_ISSET(sockfd, &rfds)) {
            if (!read_from_server()) break;
        }
        if (FD_ISSET(STDIN_FILENO, &rfds)) {
            if (!read_from_stdin()) break;
        }
    }
    close(sockfd);
    return 0;
}
