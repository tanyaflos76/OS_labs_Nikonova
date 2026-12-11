#define _POSIX_C_SOURCE 200809L
#include "common.h"
#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

static SharedMemory *global_shared = NULL;
static int global_client_index = -1;
static int global_waiting_for_guess = 0;

static int input_state(void)
{
    if (global_shared == NULL || global_client_index < 0)
    {
        return 0;
    }
    if (pthread_mutex_lock(&global_shared->mutex) != 0)
    {
        return -1;
    }
    int state = 0;
    if (global_shared->server_stopping || !global_shared->initialized)
    {
        state = -1;
    }
    else if (global_waiting_for_guess && global_shared->clients[global_client_index].room_index < 0)
    {
        state = -2;
    }
    pthread_mutex_unlock(&global_shared->mutex);
    return state;
}

static int read_line(const char *message, char *buffer, size_t size)
{
    if (message != NULL)
    {
        printf("%s", message);
        fflush(stdout);
    }
    while (1)
    {
        int state = input_state();
        if (state == -2)
        {
            return -2;
        }
        if (state == -1)
        {
            printf("\nServer is shutting down.\n");
            return -1;
        }
        struct pollfd input_fd;
        input_fd.fd = STDIN_FILENO;
        input_fd.events = POLLIN;
        input_fd.revents = 0;
        int poll_result = poll(&input_fd, 1, 200);
        if (poll_result == -1)
        {
            if (errno == EINTR)
            {
                continue;
            }
            perror("poll_failed");
            return 0;
        }
        if (poll_result == 0)
        {
            continue;
        }
        if (input_fd.revents & (POLLIN | POLLHUP))
        {
            if (fgets(buffer, (int)size, stdin) == NULL)
            {
                return 0;
            }
            size_t length = strlen(buffer);
            if (length > 0 && buffer[length - 1] == '\n')
            {
                buffer[length - 1] = '\0';
            }
            else
            {
                int ch;
                while ((ch = getchar()) != '\n' && ch != EOF)
                {
                }
            }
            return 1;
        }
        if (input_fd.revents & (POLLERR | POLLNVAL))
        {
            return 0;
        }
    }
}

static int read_integer(const char *message, int *value)
{
    char line[64];
    char *end = NULL;
    int input_status = read_line(message, line, sizeof(line));
    if (input_status != 1)
    {
        return input_status;
    }
    errno = 0;
    long parsed = strtol(line, &end, 10);
    if (errno != 0 || end == line || *end != '\0' || parsed < -2147483647L - 1 || parsed > 2147483647L)
    {
        return 2;
    }
    *value = (int)parsed;
    return 1;
}

static int valid_guess(char *guess)
{
    if (strlen(guess) != WORD_LENGTH)
    {
        return 0;
    }
    for (int i = 0; i < WORD_LENGTH; i++)
    {
        unsigned char ch = (unsigned char)guess[i];
        if (!isalpha(ch))
        {
            return 0;
        }
        guess[i] = (char)tolower(ch);
        for (int j = 0; j < i; j++)
        {
            if (guess[i] == guess[j])
            {
                return 0;
            }
        }
    }
    return 1;
}

static int create_room(SharedMemory *shared, int client_index)
{
    int max_players;
    int input_status = read_integer("How many players will be in the room? ", &max_players);
    if (input_status != 1)
    {
        printf("Invalid input.\n");
        return -1;
    }
    if (max_players < 2 || max_players > MAX_PLAYERS_IN_ROOM)
    {
        printf("Number of players must be between 2 and %d.\n", MAX_PLAYERS_IN_ROOM);
        return -1;
    }
    pthread_mutex_lock(&shared->mutex);
    int room_index = -1;
    for (int i = 0; i < MAX_ROOMS; i++)
    {
        if (!shared->rooms[i].active)
        {
            room_index = i;
            break;
        }
    }
    if (room_index == -1)
    {
        pthread_mutex_unlock(&shared->mutex);
        printf("No free rooms available.\n");
        return -1;
    }
    GameRoom *room = &shared->rooms[room_index];
    memset(room, 0, sizeof(*room));
    room->room_id = room_index + 1;
    room->max_players = max_players;
    room->current_players = 1;
    room->winner_index = -1;
    for (int i = 0; i < MAX_PLAYERS_IN_ROOM; i++)
    {
        room->player_indexes[i] = -1;
    }
    room->player_indexes[0] = client_index;
    room->active = 1;
    shared->clients[client_index].room_index = room_index;
    pthread_mutex_unlock(&shared->mutex);
    printf("Room created. Room ID: %d\n", room_index + 1);
    printf("Players: 1 / %d\n", max_players);
    return room_index;
}

static int join_room(SharedMemory *shared, int client_index)
{
    int room_id;
    if (read_integer("Enter room ID: ", &room_id) != 1)
    {
        printf("Invalid room ID.\n");
        return -1;
    }
    pthread_mutex_lock(&shared->mutex);
    int room_index = -1;
    for (int i = 0; i < MAX_ROOMS; i++)
    {
        if (shared->rooms[i].active && shared->rooms[i].room_id == room_id)
        {
            room_index = i;
            break;
        }
    }
    if (room_index == -1)
    {
        pthread_mutex_unlock(&shared->mutex);
        printf("Room not found.\n");
        return -1;
    }
    GameRoom *room = &shared->rooms[room_index];
    if (room->started || room->finished)
    {
        pthread_mutex_unlock(&shared->mutex);
        printf("The game has already started or finished.\n");
        return -1;
    }
    if (room->current_players >= room->max_players)
    {
        pthread_mutex_unlock(&shared->mutex);
        printf("Room is full.\n");
        return -1;
    }
    int player_slot = -1;
    for (int i = 0; i < MAX_PLAYERS_IN_ROOM; i++)
    {
        if (room->player_indexes[i] == -1)
        {
            player_slot = i;
            break;
        }
    }
    if (player_slot == -1)
    {
        pthread_mutex_unlock(&shared->mutex);
        printf("No free player slots.\n");
        return -1;
    }
    room->player_indexes[player_slot] = client_index;
    room->current_players++;
    shared->clients[client_index].room_index = room_index;
    int current_players = room->current_players;
    int max_room_players = room->max_players;
    pthread_mutex_unlock(&shared->mutex);
    printf("Joined room %d.\n", room_id);
    printf("Players: %d / %d\n", current_players, max_room_players);
    return room_index;
}

static void unregister_client(SharedMemory *shared, sem_t *server_sem, int client_index)
{
    pthread_mutex_lock(&shared->mutex);
    Client *client = &shared->clients[client_index];
    int room_index = client->room_index;
    if (room_index >= 0 && room_index < MAX_ROOMS)
    {
        GameRoom *room = &shared->rooms[room_index];
        if (room->active)
        {
            for (int i = 0; i < MAX_PLAYERS_IN_ROOM; i++)
            {
                if (room->player_indexes[i] == client_index)
                {
                    room->player_indexes[i] = -1;
                    room->current_players--;
                    break;
                }
            }
            if (room->current_players == 0)
            {
                memset(room, 0, sizeof(*room));
                for (int i = 0; i < MAX_PLAYERS_IN_ROOM; i++)
                {
                    room->player_indexes[i] = -1;
                }
            }
        }
    }
    client->active = 0;
    client->pid = 0;
    client->room_index = -1;
    client->guess_pending = 0;
    client->guess[0] = '\0';
    client->username[0] = '\0';
    client->response_code = EVENT_NONE;
    client->response_message[0] = '\0';
    shared->client_count--;
    pthread_mutex_unlock(&shared->mutex);
    if (sem_post(server_sem) == -1)
    {
        perror("sem_post_server_failed");
    }
}

static int play_game(SharedMemory *shared, sem_t *server_sem, int client_index)
{
    sem_t *response_sem = &shared->response_sems[client_index];
    while (1)
    {
        while (sem_wait(response_sem) == -1)
        {
            if (errno == EINTR)
            {
                continue;
            }
            perror("sem_wait_response_failed");
            return 0;
        }
        pthread_mutex_lock(&shared->mutex);
        if (!shared->initialized || shared->server_stopping)
        {
            pthread_mutex_unlock(&shared->mutex);
            printf("Server is shutting down.\n");
            return 0;
        }
        Client *client = &shared->clients[client_index];
        int event_code = client->response_code;
        int bulls = client->response_bulls;
        int cows = client->response_cows;
        char message[sizeof(client->response_message)];
        snprintf(message, sizeof(message), "%s", client->response_message);
        client->response_code = EVENT_NONE;
        pthread_mutex_unlock(&shared->mutex);
        if (message[0] != '\0')
        {
            printf("\n%s\n", message);
        }
        if (event_code == EVENT_GAME_OVER)
        {
            return 2;
        }
        if (event_code == EVENT_SERVER_STOPPED)
        {
            return 0;
        }
        if (event_code != EVENT_GAME_STARTED && event_code != EVENT_GUESS_RESULT)
        {
            continue;
        }
        (void)bulls;
        (void)cows;
        char guess[WORD_LENGTH + 16];
        while (1)
        {
            global_waiting_for_guess = 1;
            int input_status = read_line("Enter a 4-letter word with different letters (or 'quit'): ", guess, sizeof(guess));
            global_waiting_for_guess = 0;
            if (input_status == -2)
            {
                break;
            }
            if (input_status != 1)
            {
                return 0;
            }
            if (strcmp(guess, "quit") == 0)
            {
                return 1;
            }
            if (!valid_guess(guess))
            {
                printf("Invalid guess. Use exactly 4 different english letters.\n");
                continue;
            }
            break;
        }
        if (input_state() == -1)
        {
            return 0;
        }
        pthread_mutex_lock(&shared->mutex);
        if (!shared->initialized || shared->server_stopping)
        {
            pthread_mutex_unlock(&shared->mutex);
            printf("Server is shutting down.\n");
            return 0;
        }
        client = &shared->clients[client_index];
        if (client->room_index < 0)
        {
            pthread_mutex_unlock(&shared->mutex);
            continue;
        }
        memcpy(client->guess, guess, WORD_LENGTH + 1);
        client->guess_pending = 1;
        pthread_mutex_unlock(&shared->mutex);
        if (sem_post(server_sem) == -1)
        {
            perror("sem_post_server_failed");
            return 0;
        }
    }
}

int main(void)
{
    int shm_fd = shm_open(SHM_NAME, O_RDWR, 0600);
    if (shm_fd == -1)
    {
        perror("shm_open_failed");
        return 1;
    }
    SharedMemory *shared = mmap(NULL, sizeof(*shared), PROT_READ | PROT_WRITE, MAP_SHARED, shm_fd, 0);
    if (shared == MAP_FAILED)
    {
        perror("mmap_failed");
        close(shm_fd);
        return 1;
    }
    global_shared = shared;
    if (!shared->initialized || shared->server_stopping)
    {
        fprintf(stderr, "Server is not initialized.\n");
        munmap(shared, sizeof(*shared));
        close(shm_fd);
        return 1;
    }
    sem_t *server_sem = sem_open(SEM_NAME, 0);
    if (server_sem == SEM_FAILED)
    {
        perror("sem_open_failed");
        munmap(shared, sizeof(*shared));
        close(shm_fd);
        return 1;
    }
    char username[MAX_NAME];
    if (!read_line("Enter your username: ", username, sizeof(username)) || username[0] == '\0')
    {
        printf("Invalid username.\n");
        sem_close(server_sem);
        munmap(shared, sizeof(*shared));
        close(shm_fd);
        return 1;
    }
    pthread_mutex_lock(&shared->mutex);
    int client_index = -1;
    for (int i = 0; i < MAX_CLIENTS; i++)
    {
        if (!shared->clients[i].active)
        {
            client_index = i;
            break;
        }
    }
    if (client_index != -1)
    {
        Client *client = &shared->clients[client_index];
        while (sem_trywait(&shared->response_sems[client_index]) == 0)
        {
        }
        memset(client, 0, sizeof(*client));
        client->pid = getpid();
        client->room_index = -1;
        snprintf(client->username, sizeof(client->username), "%s", username);
        client->active = 1;
        shared->client_count++;
        global_client_index = client_index;
    }
    pthread_mutex_unlock(&shared->mutex);
    if (client_index == -1)
    {
        printf("Server is full.\n");
        sem_close(server_sem);
        munmap(shared, sizeof(*shared));
        close(shm_fd);
        return 1;
    }
    printf("Connected to server. PID: %d\n", (int)getpid());
    printf("Welcome, %s!\n", username);
    while (1)
    {
        printf("\n1. Create a room\n2. Join a room\n3. Exit\n");
        int choice;
        int choice_status = read_integer("Choose an action: ", &choice);
        if (choice_status == 0 || choice_status == -1)
        {
            break;
        }
        if (choice_status != 1)
        {
            printf("Invalid choice.\n");
            continue;
        }
        if (choice == 3)
        {
            break;
        }
        int room_index = -1;
        if (choice == 1)
        {
            room_index = create_room(shared, client_index);
        }
        else if (choice == 2)
        {
            room_index = join_room(shared, client_index);
        }
        else
        {
            printf("Invalid choice.\n");
            continue;
        }
        if (room_index == -1)
        {
            continue;
        }
        if (sem_post(server_sem) == -1)
        {
            perror("sem_post_server_failed");
            break;
        }
        printf("Waiting for the room to fill. Type 'quit' when prompted to leave the game.\n");
        int play_result = play_game(shared, server_sem, client_index);
        if (play_result == 2)
        {
            printf("The room is closed. You can create or join another room.\n");
            continue;
        }
        if (play_result == 1)
        {
            printf("Leaving the room...\n");
        }
        break;
    }
    unregister_client(shared, server_sem, client_index);
    global_client_index = -1;
    global_shared = NULL;
    sem_close(server_sem);
    munmap(shared, sizeof(*shared));
    close(shm_fd);
    printf("Disconnected from server.\n");
    return 0;
}
