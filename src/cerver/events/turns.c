#include <stdbool.h>
#include <stddef.h>

#include "cerver/types/types.h"

#include "cerver/config.h"

#include "cerver/events/turns.h"

#include "cerver/http/core/connection.h"

#define EVENT_TURN_SHARE_WHOLE					100

#pragma region lists

static void event_turn_list_remove (EventTurn *turn) {

	EventTurnList *list = turn->list;

	if (list) {
		if (turn->previous) turn->previous->next = turn->next;
		else list->first = turn->next;

		if (turn->next) turn->next->previous = turn->previous;
		else list->last = turn->previous;

		turn->list = NULL;
		turn->next = NULL;
		turn->previous = NULL;
	}

}

static void event_turn_list_add (EventTurnList *list, EventTurn *turn) {

	turn->list = list;
	turn->next = NULL;
	turn->previous = list->last;

	if (list->last) list->last->next = turn;
	else list->first = turn;

	list->last = turn;

}

// the list where a connection has to be, NULL without a request that waits
static EventTurnList *event_turns_list (EventTurns *turns, const EventTurn *turn) {

	const bool over = turn->limit && (turn->n_running >= turn->limit);

	return !turn->first ? NULL : (over ? &turns->over : &turns->turns);

}

#pragma endregion

#pragma region requests

bool event_turn_take (EventTurn *turn, HttpConnection *connection, HttpConnection **previous) {

	*previous = NULL;

	HttpConnection *current = turn->first;
	while (current && (current != connection)) {
		*previous = current;
		current = current->list_next;
	}

	if (current) {
		if (*previous) (*previous)->list_next = connection->list_next;
		else turn->first = connection->list_next;

		if (turn->last == connection) turn->last = *previous;

		connection->list_next = NULL;
	}

	return current != NULL;

}

void event_turn_return (EventTurn *turn, HttpConnection *connection, HttpConnection *previous) {

	connection->list_next = previous ? previous->list_next : turn->first;

	if (previous) previous->list_next = connection;
	else turn->first = connection;

	if (!connection->list_next) turn->last = connection;

}

#pragma endregion

#pragma region turns

void event_turns_pass (EventTurns *turns, EventTurn *turn) {

	event_turn_list_remove (turn);

	EventTurnList *list = event_turns_list (turns, turn);
	if (list) event_turn_list_add (list, turn);

}

void event_turns_update (EventTurns *turns, EventTurn *turn) {

	if (event_turns_list (turns, turn) != turn->list) event_turns_pass (turns, turn);

}

void event_turns_add (EventTurns *turns, EventTurn *turn, HttpConnection *connection) {

	event_turn_return (turn, connection, turn->last);

	event_turns_update (turns, turn);

}

HttpConnection *event_turns_next (const EventTurns *turns) {

	const EventTurn *turn = turns->turns.first ? turns->turns.first : turns->over.first;

	HttpConnection *next = turn ? turn->first : NULL;

	// the ones with the same urgency keep the order in which they arrived
	for (HttpConnection *connection = next; connection; connection = connection->list_next) {
		if (http_connection_urgency (connection) < http_connection_urgency (next)) next = connection;
	}

	return next;

}

unsigned int event_turn_limit (const unsigned int n_threads, const unsigned int share) {

	const unsigned int limit = (unsigned int) (((u64) n_threads * share) / EVENT_TURN_SHARE_WHOLE);

	return limit ? limit : 1;

}

#pragma endregion
