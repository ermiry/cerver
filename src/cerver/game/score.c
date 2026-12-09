#include <stdarg.h>
#include <stdbool.h>
#include <stdlib.h>
#include <string.h>

#include "cerver/types/types.h"

#include "cerver/collections/avl.h"
#include "cerver/collections/dlist.h"
#include "cerver/collections/htab.h"

#include "cerver/game/game.h"
#include "cerver/game/lobby.h"
#include "cerver/game/player.h"
#include "cerver/game/score.h"

// a score manager for any game: player name -> (score type -> value)
// the names are keys with their '\0', every value is allocated and owned by its player's table

#pragma region values

static size_t game_score_key_size (const char *key) {

	return strlen (key) + 1;

}

static i32 game_score_clamp (const i64 value) {

	return (value > 0) ? (i32) value : 0;

}

static void game_score_player_delete (void *scores_ptr) {

	htab_destroy ((Htab *) scores_ptr);

}

static Htab *game_score_player_scores (const ScoreBoard *sb, const char *playerName) {

	return (Htab *) htab_get (sb->scores, playerName, game_score_key_size (playerName));

}

static i32 *game_score_value (const ScoreBoard *sb, const char *playerName, const char *scoreType) {

	Htab *scores = game_score_player_scores (sb, playerName);

	return scores ? (i32 *) htab_get (scores, scoreType, game_score_key_size (scoreType)) : NULL;

}

// adds a score type with 0 to the scores of a player
static void game_score_value_add (Htab *scores, const char *scoreType) {

	if (!scores) return;

	i32 *value = (i32 *) calloc (1, sizeof (i32));
	if (value && htab_insert (scores, scoreType, game_score_key_size (scoreType), value, sizeof (i32))) {
		free (value);
	}

}

static int game_score_type_idx (const ScoreBoard *sb, const char *scoreType) {

	for (int i = 0; i < sb->scoresNum; i++) {
		if (!strcmp (sb->scoreTypes[i], scoreType)) return i;
	}

	return -1;

}

static int game_score_player_idx (const ScoreBoard *sb, const char *playerName) {

	for (int i = 0; i < sb->registeredPlayers; i++) {
		if (!strcmp (sb->playerNames[i], playerName)) return i;
	}

	return -1;

}

#pragma endregion

#pragma region main

ScoreBoard *game_score_new (void) {

	ScoreBoard *sb = (ScoreBoard *) calloc (1, sizeof (ScoreBoard));
	if (sb) {
		sb->scores = htab_create (SCORE_DEFAULT_SIZE, NULL, game_score_player_delete);
	}

	return sb;

}

ScoreBoard *game_score_create (unsigned int playersNum, unsigned int scoresNum, ...) {

	ScoreBoard *sb = (ScoreBoard *) calloc (1, sizeof (ScoreBoard));
	if (sb) {
		sb->scores = htab_create (playersNum, NULL, game_score_player_delete);
		sb->scoreTypes = (char **) calloc (scoresNum ? scoresNum : 1, sizeof (char *));

		// a board without memory for its scores or its types is not returned
		if (!sb->scores || !sb->scoreTypes) {
			game_score_delete (sb);
			return NULL;
		}

		va_list valist;
		va_start (valist, scoresNum);

		unsigned int copied = 0;
		while (copied < scoresNum) {
			char *type = strdup (va_arg (valist, char *));
			if (!type) break;

			sb->scoreTypes[copied] = type;
			copied += 1;
		}

		va_end (valist);

		sb->scoresNum = copied;

		// a board without the copy of one of its types is not returned (its methods read the NULL type)
		if (copied < scoresNum) {
			game_score_delete (sb);
			sb = NULL;
		}
	}

	return sb;

}

void game_score_delete (ScoreBoard *sb) {

	if (sb) {
		if (sb->scores) htab_destroy (sb->scores);

		for (int i = 0; i < sb->scoresNum; i++) free (sb->scoreTypes[i]);
		free (sb->scoreTypes);

		for (int i = 0; i < sb->registeredPlayers; i++) free (sb->playerNames[i]);
		free (sb->playerNames);

		free (sb);
	}

}

#pragma endregion

#pragma region types

void game_score_add_scoreType (ScoreBoard *sb, const char *newScore) {

	if (!sb || !newScore || (game_score_type_idx (sb, newScore) >= 0)) return;

	// without its copy the type is not added (the methods read the NULL type)
	char *type = strdup (newScore);
	if (!type) return;

	char **types = (char **) realloc (sb->scoreTypes, (sb->scoresNum + 1) * sizeof (char *));
	if (!types) {
		free (type);
		return;
	}

	sb->scoreTypes = types;
	sb->scoreTypes[sb->scoresNum] = type;
	sb->scoresNum += 1;

	for (int i = 0; i < sb->registeredPlayers; i++) {
		game_score_value_add (game_score_player_scores (sb, sb->playerNames[i]), newScore);
	}

}

// adds the players of the lobby by their ids, the players without an id are skipped
void game_score_add_lobby_players (ScoreBoard *sb, const Lobby *lobby) {

	if (sb && lobby) {
		game_cerver_lock (lobby->cerver);

		for (ListElement *le = dlist_start (lobby->players); le; le = le->next) {
			const Player *player = (const Player *) le->data;
			if (player->id) (void) game_score_add_player (sb, player->id->str);
		}

		game_cerver_unlock (lobby->cerver);
	}

}

u8 game_score_remove_scoreType (ScoreBoard *sb, const char *oldScore) {

	const int idx = (sb && oldScore) ? game_score_type_idx (sb, oldScore) : -1;
	if (idx < 0) return 1;

	for (int i = 0; i < sb->registeredPlayers; i++) {
		Htab *scores = game_score_player_scores (sb, sb->playerNames[i]);
		free (htab_remove (scores, oldScore, game_score_key_size (oldScore)));
	}

	free (sb->scoreTypes[idx]);

	for (int i = idx; i < (sb->scoresNum - 1); i++) sb->scoreTypes[i] = sb->scoreTypes[i + 1];
	sb->scoresNum -= 1;

	return 0;

}

#pragma endregion

#pragma region players

// the scores of a new player, every type in 0
static Htab *game_score_player_scores_create (const ScoreBoard *sb) {

	Htab *scores = htab_create (sb->scoresNum, NULL, free);
	if (scores) {
		for (int i = 0; i < sb->scoresNum; i++) game_score_value_add (scores, sb->scoreTypes[i]);
	}

	return scores;

}

// a player that could not be added leaves nothing behind
static u8 game_score_add_player_failed (char *name, Htab *scores) {

	if (scores) htab_destroy (scores);
	free (name);

	return 1;

}

// the name is copied before the player is inserted: without its copy the player was registered with a NULL name,
// that the next remove or the next score type read
u8 game_score_add_player (ScoreBoard *sb, const char *playerName) {

	if (!sb || !playerName || game_score_player_scores (sb, playerName)) return 1;

	char **names = (char **) realloc (sb->playerNames, (sb->registeredPlayers + 1) * sizeof (char *));
	if (!names) return 1;
	sb->playerNames = names;

	char *name = strdup (playerName);
	Htab *scores = name ? game_score_player_scores_create (sb) : NULL;

	if (!scores || htab_insert (sb->scores, playerName, game_score_key_size (playerName), scores, sizeof (Htab))) {
		return game_score_add_player_failed (name, scores);
	}

	sb->playerNames[sb->registeredPlayers] = name;
	sb->registeredPlayers += 1;

	return 0;

}

u8 game_score_remove_player (ScoreBoard *sb, const char *playerName) {

	const int idx = (sb && playerName) ? game_score_player_idx (sb, playerName) : -1;
	if (idx < 0) return 1;

	Htab *scores = (Htab *) htab_remove (sb->scores, playerName, game_score_key_size (playerName));
	if (scores) htab_destroy (scores);

	free (sb->playerNames[idx]);

	for (int i = idx; i < (sb->registeredPlayers - 1); i++) sb->playerNames[i] = sb->playerNames[i + 1];
	sb->registeredPlayers -= 1;

	return 0;

}

#pragma endregion

#pragma region scores

void game_score_set (ScoreBoard *sb, const char *playerName, const char *scoreType, i32 value) {

	i32 *current = (sb && playerName && scoreType) ? game_score_value (sb, playerName, scoreType) : NULL;

	if (current) *current = game_score_clamp (value);

}

i32 game_score_get (ScoreBoard *sb, const char *playerName, const char *scoreType) {

	const i32 *current = (sb && playerName && scoreType) ? game_score_value (sb, playerName, scoreType) : NULL;

	return current ? *current : -1;

}

void game_score_update (ScoreBoard *sb, const char *playerName, const char *scoreType, i32 value) {

	i32 *current = (sb && playerName && scoreType) ? game_score_value (sb, playerName, scoreType) : NULL;

	if (current) *current = game_score_clamp ((i64) *current + (i64) value);

}

void game_score_reset (ScoreBoard *sb, const char *playerName) {

	if (!sb || !playerName) return;

	for (int i = 0; i < sb->scoresNum; i++) {
		i32 *current = game_score_value (sb, playerName, sb->scoreTypes[i]);
		if (current) *current = 0;
	}

}

#pragma endregion
