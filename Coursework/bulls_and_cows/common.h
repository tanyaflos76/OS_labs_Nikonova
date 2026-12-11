#ifndef COMMON_H
#define COMMON_H

#include <sys/types.h>
#include <pthread.h>
#include <semaphore.h>
#define SHM_NAME "/bulls_and_cows"
#define SEM_NAME "/bulls_and_cows_sem"
#define MAX_CLIENTS 20
#define MAX_NAME 32
#define MAX_ROOMS 10
#define MAX_PLAYERS_IN_ROOM 20
#define MAX_WORD_LENGTH 32
#define WORD_LENGTH 4
#define EVENT_NONE 0
#define EVENT_GAME_STARTED 1
#define EVENT_GUESS_RESULT 2
#define EVENT_GAME_OVER 3
#define EVENT_SERVER_STOPPED 4

typedef struct
{
    int active;
    pid_t pid;
    char username[MAX_NAME];
    int room_index;
    int guess_pending;
    char guess[WORD_LENGTH + 1];
    int response_code;
    int response_bulls;
    int response_cows;
    char response_message[128];
} Client;

typedef struct
{
    int active;
    int room_id;
    int max_players;
    int current_players;
    int started;
    int finished;
    char secret_word[MAX_WORD_LENGTH];
    int player_indexes[MAX_PLAYERS_IN_ROOM];
    int winner_index;
    int bulls;
    int cows;
} GameRoom;

typedef struct
{
    int initialized;
    int server_stopping;
    pid_t server_pid;
    pthread_mutex_t mutex;
    sem_t response_sems[MAX_CLIENTS];
    int client_count;
    Client clients[MAX_CLIENTS];
    GameRoom rooms[MAX_ROOMS];
} SharedMemory;

#endif
