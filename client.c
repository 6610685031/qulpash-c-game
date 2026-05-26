// quiplash game client side
// compile code in linux command line: gcc -o client client.c -lpthread
// run command in linux command line: ./client <server-ip> [port]

#include <arpa/inet.h>
#include <ctype.h>
#include <errno.h>
#include <netinet/in.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/types.h>
#include <unistd.h>

#define DEFAULT_PORT 5555
#define BUF_SIZE 1024
#define MAX_NAME 32

static int use_color = 0;

#define C_RESET (use_color ? "\033[0m" : "")
#define C_BOLD (use_color ? "\033[1m" : "")
#define C_DIM (use_color ? "\033[2m" : "")
#define C_RED (use_color ? "\033[31m" : "")
#define C_GREEN (use_color ? "\033[32m" : "")
#define C_YELLOW (use_color ? "\033[33m" : "")
#define C_BLUE (use_color ? "\033[34m" : "")
#define C_MAG (use_color ? "\033[35m" : "")
#define C_CYAN (use_color ? "\033[36m" : "")

static int sock_fd = -1;
static pthread_mutex_t game_lock = PTHREAD_MUTEX_INITIALIZER;
static int current_prompt = -1;
static int current_vote = -1;
static int ans_count = 0;
static char my_name[MAX_NAME] = {0};
static int has_name = 0;

static int pq_ids[4];
static char pq_texts[4][BUF_SIZE];
static int pq_len = 0;

// save sentence from server in queue while waiting for user to answer

static void push_prompt(int id, const char *txt)
{
    if (pq_len >= 4)
        return;
    pq_ids[pq_len] = id;
    strncpy(pq_texts[pq_len], txt, BUF_SIZE - 1);
    pq_texts[pq_len][BUF_SIZE - 1] = 0;
    pq_len++;
}

// load next sentence when finished answering question

static int pop_prompt(int *id, char *txt, int max_len)
{
    if (!pq_len)
        return 0;
    *id = pq_ids[0];
    strncpy(txt, pq_texts[0], max_len - 1);
    txt[max_len - 1] = 0;
    for (int i = 1; i < pq_len; i++)
    {
        pq_ids[i - 1] = pq_ids[i];
        memcpy(pq_texts[i - 1], pq_texts[i], BUF_SIZE);
    }
    pq_len--;
    return 1;
}

// send string over socket

static void send_data(const char *s)
{
    if (sock_fd < 0)
        return;
    int len = strlen(s);
    int total = 0;
    while (total < len)
    {
        int w = send(sock_fd, s + total, len - total, 0);
        if (w < 0)
        {
            if (errno == EINTR)
                continue;
            break;
        }
        total += w;
    }
}

// send formatted text to server with newline using send_data function

static void send_fmt(const char *fmt, ...)
{
    char buf[BUF_SIZE];
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(buf, BUF_SIZE - 1, fmt, ap);
    va_end(ap);
    if (n < 0)
        return;
    if (n > BUF_SIZE - 2)
        n = BUF_SIZE - 2;
    buf[n] = '\n';
    buf[n + 1] = '\0';
    send_data(buf);
}

// remove white space and newline from string

static void trim_str(char *s)
{
    char *p = s;
    while (*p && isspace((unsigned char)*p))
        p++;
    memmove(s, p, strlen(p) + 1);
    int n = strlen(s);
    while (n > 0 && isspace((unsigned char)s[n - 1]))
        s[--n] = '\0';
}

// tell user instruction on what to do next

static void print_prompt_indicator(void)
{
    if (!has_name)
    {
        printf("%sEnter your name>%s ", C_BOLD, C_RESET);
    }
    else if (current_prompt >= 0)
    {
        printf("%sYour answer>%s ", C_GREEN, C_RESET);
    }
    else if (current_vote >= 0)
    {
        printf("%sVote (A or B)>%s ", C_YELLOW, C_RESET);
    }
    else
    {
        printf("%s>%s ", C_DIM, C_RESET);
    }
    fflush(stdout);
}

// main logic to process what server is sending

static void process_server_msg(char *line)
{
    printf("\r\033[K");

    if (strncmp(line, "WELCOME|", 8) == 0)
    {
        printf("%s%s%s\n", C_CYAN, line + 8, C_RESET);
        if (has_name)
            send_fmt("NAME|%s", my_name);
    }
    else if (strncmp(line, "NAME_OK", 7) == 0)
    {
        has_name = 1;
        printf("%sName accepted: %s%s\n", C_GREEN, my_name, C_RESET);
    }
    else if (strncmp(line, "NAME_BAD|", 9) == 0)
    {
        printf("%sName rejected: %s%s\n", C_RED, line + 9, C_RESET);
        has_name = 0;
        my_name[0] = '\0';
    }
    else if (strncmp(line, "LOBBY|", 6) == 0)
    {
        printf("%s[lobby] %s%s\n", C_DIM, line + 6, C_RESET);
    }
    else if (strncmp(line, "INFO|", 5) == 0)
    {
        printf("%s%s%s\n", C_BLUE, line + 5, C_RESET);
    }
    else if (strncmp(line, "WAIT|", 5) == 0)
    {
        printf("%s%s%s\n", C_DIM, line + 5, C_RESET);
    }
    else if (strncmp(line, "PROMPT|", 7) == 0)
    {
        char *str = line + 7;
        char *p = strchr(str, '|');
        if (!p)
            return;
        *p++ = '\0';
        int pid = atoi(str);

        if (current_prompt == -1)
        {
            current_prompt = pid;
            ans_count = 0;
            printf("\n%s━━━ PROMPT ━━━%s\n", C_MAG, C_RESET);
            printf("%s%s%s\n", C_BOLD, p, C_RESET);
            printf("%s(type your funniest answer and press enter)%s\n", C_DIM,
                   C_RESET);
        }
        else if (current_prompt != pid)
        {
            push_prompt(pid, p);
            printf("%s(another prompt queued — you'll see it after this one)%s\n",
                   C_DIM, C_RESET);
        }
    }
    else if (strncmp(line, "VOTE|", 5) == 0)
    {
        char *pid_s = line + 5;
        char *p = strchr(pid_s, '|');
        if (!p)
            return;
        *p++ = '\0';
        char *a = strchr(p, '|');
        if (!a)
            return;
        *a++ = '\0';
        char *b = strchr(a, '|');
        if (!b)
            return;
        *b++ = '\0';

        current_vote = atoi(pid_s);
        printf("\n%s━━━ VOTE ━━━%s\n", C_YELLOW, C_RESET);
        printf("%sPrompt:%s %s\n", C_BOLD, C_RESET, p);
        printf("  %sA)%s %s\n", C_BOLD, C_RESET, a);
        printf("  %sB)%s %s\n", C_BOLD, C_RESET, b);
        printf("%s(type A or B and press enter)%s\n", C_DIM, C_RESET);
    }
    else if (strncmp(line, "RESULT|", 7) == 0)
    {
        printf("%s%s%s\n", C_CYAN, line + 7, C_RESET);
        current_vote = -1;
    }
    else if (strncmp(line, "SCORES|", 7) == 0)
    {
        printf("\n%s━━━ SCOREBOARD ━━━%s\n", C_MAG, C_RESET);
        char *t = strtok(line + 7, ",");
        while (t)
        {
            char *c = strrchr(t, ':');
            if (c)
            {
                *c = '\0';
                printf("  %s%-20s%s %s%s pts%s\n", C_BOLD, t, C_RESET, C_GREEN, c + 1,
                       C_RESET);
            }
            t = strtok(NULL, ",");
        }
        printf("\n");
    }
    else if (strncmp(line, "GAMEOVER|", 9) == 0)
    {
        printf("\n%sGAME OVER: %s%s\n\n", C_YELLOW, line + 9, C_RESET);
    }
    else if (strncmp(line, "PING", 4) != 0)
    {
        printf("%s%s%s\n", C_DIM, line, C_RESET);
    }
    print_prompt_indicator();
}

// listen to socket and call other function to process server message

static void *server_thread_func(void *arg)
{
    (void)arg;
    char buf[BUF_SIZE];
    int blen = 0;
    char tmp[BUF_SIZE];

    while (1)
    {
        int n = recv(sock_fd, tmp, sizeof(tmp), 0);
        if (n <= 0)
        {
            if (n == 0)
                printf("\n%sServer closed connection.%s\n", C_RED, C_RESET);
            else
                perror("\nrecv");
            exit(0);
        }

        pthread_mutex_lock(&game_lock);
        for (int i = 0; i < n; i++)
        {
            char c = tmp[i];
            if (c == '\r')
                continue;
            if (c == '\n')
            {
                buf[blen] = 0;
                process_server_msg(buf);
                blen = 0;
            }
            else if (blen < BUF_SIZE - 1)
            {
                buf[blen++] = c;
            }
            else
            {
                blen = 0;
            }
        }
        pthread_mutex_unlock(&game_lock);
    }
    return NULL;
}

// think about what to do with user input then send to server by calling
// send_fmt function

static void process_input(char *line)
{
    trim_str(line);
    if (!line[0])
    {
        print_prompt_indicator();
        return;
    }

    if (!strcmp(line, "/quit") || !strcmp(line, "/q"))
    {
        send_fmt("QUIT");
        printf("Goodbye!\n");
        exit(0);
    }

    if (!has_name)
    {
        if (strlen(line) >= MAX_NAME)
        {
            printf("%sName too long (max %d).%s\n", C_RED, MAX_NAME - 1, C_RESET);
        }
        else
        {
            strcpy(my_name, line);
            send_fmt("NAME|%s", my_name);
            return;
        }
        print_prompt_indicator();
        return;
    }

    if (current_vote >= 0)
    {
        char c = line[0];
        if (c == 'a' || c == 'A')
        {
            send_fmt("VOTE|%d|A", current_vote);
            current_vote = -1;
            printf("%sVote sent.%s\n", C_GREEN, C_RESET);
        }
        else if (c == 'b' || c == 'B')
        {
            send_fmt("VOTE|%d|B", current_vote);
            current_vote = -1;
            printf("%sVote sent.%s\n", C_GREEN, C_RESET);
        }
        else
        {
            printf("%sPlease type A or B.%s\n", C_RED, C_RESET);
        }
        print_prompt_indicator();
        return;
    }

    if (current_prompt >= 0)
    {
        send_fmt("ANSWER|%d|%s", current_prompt, line);
        ans_count++;
        current_prompt = -1;

        int qid;
        char qtxt[BUF_SIZE];
        if (pop_prompt(&qid, qtxt, sizeof(qtxt)))
        {
            current_prompt = qid;
            printf("\n%s━━━ NEXT PROMPT ━━━%s\n", C_MAG, C_RESET);
            printf("%s%s%s\n", C_BOLD, qtxt, C_RESET);
            printf("%s(type your funniest answer and press enter)%s\n", C_DIM,
                   C_RESET);
        }
        print_prompt_indicator();
        return;
    }

    printf("%s(nothing to do right now)%s\n", C_DIM, C_RESET);
    print_prompt_indicator();
}

// listen to user input then send to process_input function

static void *stdin_thread_func(void *arg)
{
    (void)arg;
    char buf[BUF_SIZE];
    int blen = 0;
    char tmp[BUF_SIZE];

    while (1)
    {
        int n = read(0, tmp, sizeof(tmp));
        if (n <= 0)
            exit(0);

        pthread_mutex_lock(&game_lock);
        for (int i = 0; i < n; i++)
        {
            char c = tmp[i];
            if (c == '\r')
                continue;
            if (c == '\n')
            {
                buf[blen] = 0;
                process_input(buf);
                blen = 0;
            }
            else if (blen < BUF_SIZE - 1)
            {
                buf[blen++] = c;
            }
            else
            {
                blen = 0;
            }
        }
        pthread_mutex_unlock(&game_lock);
    }
    return NULL;
}

// main funciton to connect to server and handle both server and user action

int main(int argc, char **argv)
{
    setvbuf(stdout, NULL, _IOLBF, 0);
    if (argc < 2)
    {
        fprintf(stderr, "Usage: %s <server-ip> [port]\n", argv[0]);
        return 1;
    }

    const char *host = argv[1];
    int port = (argc >= 3) ? atoi(argv[2]) : DEFAULT_PORT;

    if (isatty(1))
        use_color = 1;

    sock_fd = socket(AF_INET, SOCK_STREAM, 0);
    if (sock_fd < 0)
    {
        perror("socket");
        return 1;
    }

    struct sockaddr_in srv = {0};
    srv.sin_family = AF_INET;
    srv.sin_port = htons(port);
    if (inet_pton(AF_INET, host, &srv.sin_addr) != 1)
    {
        fprintf(stderr, "Invalid IP: %s\n", host);
        return 1;
    }

    printf("%sConnecting to %s:%d ...%s\n", C_DIM, host, port, C_RESET);
    if (connect(sock_fd, (struct sockaddr *)&srv, sizeof(srv)) < 0)
    {
        perror("connect");
        return 1;
    }

    printf("%sConnected!%s  (type /quit to leave)\n", C_GREEN, C_RESET);
    print_prompt_indicator();

    pthread_t srv_tid, stdin_tid;
    pthread_create(&srv_tid, NULL, server_thread_func, NULL);
    pthread_create(&stdin_tid, NULL, stdin_thread_func, NULL);

    pthread_join(srv_tid, NULL);
    pthread_join(stdin_tid, NULL);

    close(sock_fd);
    return 0;
}