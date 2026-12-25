#ifndef _CERVER_TESTS_GAME_H_
#define _CERVER_TESTS_GAME_H_

// the lobbies in memory, without network
extern void game_tests_lobbies (void);

// the game requests of clients to a game cerver in the same process, with poll and threads
extern void game_tests_requests (void);

// the connections of the players between the cerver poll and the poll of their lobby
extern void game_tests_polls (void);

// called by the game_cerver_lock () of the tests right after the thread takes the lock
extern void polls_lock_taken (void);

// the lobbies that end while their threads run, with the lock of the game cerver and with its cerver
extern void game_tests_ending (void);

#endif
