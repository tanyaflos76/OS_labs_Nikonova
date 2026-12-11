#define _POSIX_C_SOURCE 200809L

#include "common.h"
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>

static volatile sig_atomic_t stop_requested = 0;
static sem_t *server_sem = NULL;

static const char *word_list[] = {
    "lamp", "bird", "fish", "cold",
    "star", "wind", "milk", "road",
    "wolf", "hand", "desk", "jump"};

static void handle_sigint(int signal_number)
{
    (void)signal_number;
    stop_requested = 1;
    if (server_sem != NULL)
    {
        sem_post(server_sem);
    }
}

static void generate_secret_word(char *destination)
{
    size_t count = sizeof(word_list) / sizeof(word_list[0]);
    size_t index = (size_t)rand() % count;
    snprintf(destination, MAX_WORD_LENGTH, "%s", word_list[index]);
}

static int count_bulls(const char *secret, const char *guess)
{
    int bulls = 0;
    for (int i = 0; i < WORD_LENGTH; i++)
    {
        if (secret[i] == guess[i])
        {
            bulls++;
        }
    }
    return bulls;
}

static int count_cows(const char *secret, const char *guess)
{
    int cows = 0;
    for (int i = 0; i < WORD_LENGTH; i++)
    {
        for (int j = 0; j < WORD_LENGTH; j++)
        {
            if (i != j && secret[i] == guess[j])
            {
                cows++;
            }
        }
    }
    return cows;
}

static void notify_client(SharedMemory *shared, int client_index, int event_code, const char *message, int bulls, int cows)
{
    Client *client = &shared->clients[client_index];
    if (!client->active)
    {
        return;
    }
    client->response_code = event_code;
    client->response_bulls = bulls;
    client->response_cows = cows;
    snprintf(client->response_message, sizeof(client->response_message), "%s", message);
    if (sem_post(&shared->response_sems[client_index]) == -1)
    {
        perror("sem_post_response_failed");
    }
}

static void notify_room(SharedMemory *shared, GameRoom *room, int event_code, const char *message, int bulls, int cows)
{
    for (int i = 0; i < MAX_PLAYERS_IN_ROOM; i++)
    {
        int client_index = room->player_indexes[i];
        if (client_index >= 0 && client_index < MAX_CLIENTS)
        {
            notify_client(shared, client_index, event_code, message, bulls, cows);
        }
    }
}

static int find_room_for_client(SharedMemory *shared, int client_index)
{
    int room_index = shared->clients[client_index].room_index;
    if (room_index < 0 || room_index >= MAX_ROOMS)
    {
        return -1;
    }
    if (!shared->rooms[room_index].active)
    {
        return -1;
    }
    return room_index;
}

static void start_full_rooms(SharedMemory *shared)
{
    for (int i = 0; i < MAX_ROOMS; i++)
    {
        GameRoom *room = &shared->rooms[i];
        if (room->active && !room->started && room->current_players == room->max_players)
        {
            room->started = 1;
            generate_secret_word(room->secret_word);
            printf("Room %d: secret word = %s\n", room->room_id, room->secret_word);
            fflush(stdout);
            char message[128];
            snprintf(message, sizeof(message), "Room %d is full. The game has started!", room->room_id);
            printf("Game in room %d started.\n", room->room_id);
            notify_room(shared, room, EVENT_GAME_STARTED, message, 0, 0);
        }
    }
}

static void process_guesses(SharedMemory *shared)
{
    for (int client_index = 0; client_index < MAX_CLIENTS; client_index++)
    {
        Client *client = &shared->clients[client_index];
        if (!client->active || !client->guess_pending)
        {
            continue;
        }
        client->guess_pending = 0;
        int room_index = find_room_for_client(shared, client_index);
        if (room_index == -1)
        {
            notify_client(shared, client_index, EVENT_GUESS_RESULT, "Your room no longer exists.", 0, 0);
            continue;
        }
        GameRoom *room = &shared->rooms[room_index];
        if (!room->started || room->finished)
        {
            continue;
        }
        room->bulls = count_bulls(room->secret_word, client->guess);
        room->cows = count_cows(room->secret_word, client->guess);
        printf("Room %d: %s guessed %s -> %d bulls, %d cows\n", room->room_id, client->username, client->guess, room->bulls, room->cows);
        if (room->bulls == WORD_LENGTH)
        {
            room->finished = 1;
            room->winner_index = client_index;
            char message[128];
            snprintf(message, sizeof(message), "%s won room %d! The word was %s.", client->username, room->room_id, room->secret_word);
            printf("%s\n", message);
            notify_room(shared, room, EVENT_GAME_OVER, message, room->bulls, room->cows);
            for (int i = 0; i < MAX_PLAYERS_IN_ROOM; i++)
            {
                int player_index = room->player_indexes[i];
                if (player_index >= 0 && player_index < MAX_CLIENTS)
                {
                    shared->clients[player_index].room_index = -1;
                    shared->clients[player_index].guess_pending = 0;
                }
            }
            memset(room, 0, sizeof(*room));
            for (int i = 0; i < MAX_PLAYERS_IN_ROOM; i++)
            {
                room->player_indexes[i] = -1;
            }
        }
        else
        {
            char message[128];
            snprintf(message, sizeof(message), "Your guess: %s. Result: %d bulls and %d cows.", client->guess, room->bulls, room->cows);
            notify_client(shared, client_index, EVENT_GUESS_RESULT, message, room->bulls, room->cows);
        }
    }
}

static void print_rooms(SharedMemory *shared)
{
    for (int i = 0; i < MAX_ROOMS; i++)
    {
        GameRoom *room = &shared->rooms[i];
        if (room->active)
        {
            printf("Room %d: %d / %d players%s\n", room->room_id, room->current_players, room->max_players, room->started ? " (started)" : "");
        }
    }
    fflush(stdout);
}

int main(void)
{
    int shm_fd = shm_open(SHM_NAME, O_CREAT | O_EXCL | O_RDWR, 0600);
    if (shm_fd == -1)
    {
        perror("shm_open_failed");
        return 1;
    }
    if (ftruncate(shm_fd, sizeof(SharedMemory)) == -1)
    {
        perror("ftruncate_failed");
        close(shm_fd);
        shm_unlink(SHM_NAME);
        return 1;
    }
    SharedMemory *shared = mmap(NULL, sizeof(SharedMemory), PROT_READ | PROT_WRITE, MAP_SHARED, shm_fd, 0);
    if (shared == MAP_FAILED)
    {
        perror("mmap_failed");
        close(shm_fd);
        shm_unlink(SHM_NAME);
        return 1;
    }
    memset(shared, 0, sizeof(*shared));
    for (int i = 0; i < MAX_ROOMS; i++)
    {
        for (int j = 0; j < MAX_PLAYERS_IN_ROOM; j++)
        {
            shared->rooms[i].player_indexes[j] = -1;
        }
    }
    pthread_mutexattr_t mutex_attr;
    if (pthread_mutexattr_init(&mutex_attr) != 0 || pthread_mutexattr_setpshared(&mutex_attr, PTHREAD_PROCESS_SHARED) != 0 || pthread_mutex_init(&shared->mutex, &mutex_attr) != 0)
    {
        fprintf(stderr, "Cannot initialize process-shared mutex.\n");
        pthread_mutexattr_destroy(&mutex_attr);
        munmap(shared, sizeof(*shared));
        close(shm_fd);
        shm_unlink(SHM_NAME);
        return 1;
    }
    pthread_mutexattr_destroy(&mutex_attr);
    int initialized_sems = 0;
    for (int i = 0; i < MAX_CLIENTS; i++)
    {
        if (sem_init(&shared->response_sems[i], 1, 0) == -1)
        {
            perror("sem_init_failed");
            for (int j = 0; j < initialized_sems; j++)
            {
                sem_destroy(&shared->response_sems[j]);
            }
            pthread_mutex_destroy(&shared->mutex);
            munmap(shared, sizeof(*shared));
            close(shm_fd);
            shm_unlink(SHM_NAME);
            return 1;
        }
        initialized_sems++;
    }
    sem_t *sem = sem_open(SEM_NAME, O_CREAT | O_EXCL, 0600, 0);
    if (sem == SEM_FAILED)
    {
        perror("sem_open_failed");
        for (int i = 0; i < MAX_CLIENTS; i++)
        {
            sem_destroy(&shared->response_sems[i]);
        }
        pthread_mutex_destroy(&shared->mutex);
        munmap(shared, sizeof(*shared));
        close(shm_fd);
        shm_unlink(SHM_NAME);
        return 1;
    }
    srand((unsigned int)(time(NULL) ^ getpid()));
    shared->server_pid = getpid();
    shared->initialized = 1;
    printf("Server started\n");
    printf("Server PID: %d\n", (int)shared->server_pid);
    printf("Waiting for clients...\n");
    server_sem = sem;
    struct sigaction action;
    memset(&action, 0, sizeof(action));
    action.sa_handler = handle_sigint;
    sigemptyset(&action.sa_mask);
    if (sigaction(SIGINT, &action, NULL) == -1)
    {
        perror("sigaction_failed");
        server_sem = NULL;
        sem_close(sem);
        sem_unlink(SEM_NAME);
        for (int i = 0; i < MAX_CLIENTS; i++)
        {
            sem_destroy(&shared->response_sems[i]);
        }
        pthread_mutex_destroy(&shared->mutex);
        munmap(shared, sizeof(*shared));
        close(shm_fd);
        shm_unlink(SHM_NAME);
        return 1;
    }
    while (!stop_requested)
    {
        if (sem_wait(sem) == -1)
        {
            if (errno == EINTR && stop_requested)
            {
                break;
            }
            if (errno == EINTR)
            {
                continue;
            }
            perror("sem_wait_failed");
            break;
        }
        if (stop_requested)
        {
            break;
        }
        if (pthread_mutex_lock(&shared->mutex) != 0)
        {
            fprintf(stderr, "Mutex lock failed.\n");
            break;
        }
        start_full_rooms(shared);
        process_guesses(shared);
        print_rooms(shared);
        pthread_mutex_unlock(&shared->mutex);
    }
    printf("Stopping server...\n");
    server_sem = NULL;
    pthread_mutex_lock(&shared->mutex);
    shared->initialized = 0;
    shared->server_stopping = 1;
    for (int i = 0; i < MAX_CLIENTS; i++)
    {
        if (shared->clients[i].active)
        {
            notify_client(shared, i, EVENT_SERVER_STOPPED, "The server is shutting down.", 0, 0);
        }
    }
    pthread_mutex_unlock(&shared->mutex);
    while (1)
    {
        pthread_mutex_lock(&shared->mutex);
        int remaining_clients = shared->client_count;
        pthread_mutex_unlock(&shared->mutex);
        if (remaining_clients == 0)
        {
            break;
        }
        while (sem_wait(sem) == -1 && errno == EINTR)
        {
        }
    }
    sem_close(sem);
    sem_unlink(SEM_NAME);
    for (int i = 0; i < MAX_CLIENTS; i++)
    {
        sem_destroy(&shared->response_sems[i]);
    }
    pthread_mutex_destroy(&shared->mutex);
    munmap(shared, sizeof(*shared));
    close(shm_fd);
    shm_unlink(SHM_NAME);
    printf("Server stopped\n");
    return 0;
}
