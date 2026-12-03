/**
 * @file cerver/core/serialization.h
 * @brief The summary of a cerver that it sends to its clients, with its schema.
 */

#ifndef _CERVER_CORE_SERIALIZATION_H_
#define _CERVER_CORE_SERIALIZATION_H_

#include "cerver/types/types.h"

#include "cerver/config.h"

#include "cerver/core/cerver.h"
#include "cerver/core/report.h"
#include "cerver/packets/serializer.h"

#ifdef __cplusplus
extern "C" {
#endif

struct _Packet;

/**
 * @defgroup core_serialization Serialization
 * @ingroup core
 * @brief The summary of a cerver, encoded with the serializer.
 * @{
 */

/** @brief The size of the name of a summary, like #CERVER_INFO_NAME_SIZE. */
#define CERVER_SUMMARY_NAME_SIZE			128

/** @brief The size of the welcome message of a summary, like #CERVER_INFO_WELCOME_SIZE. */
#define CERVER_SUMMARY_WELCOME_SIZE			512

/** @brief The bytes of the map, the version, the keys, the lengths and the values that are not texts. */
#define CERVER_SUMMARY_ENCODING_OVERHEAD	64

/** @brief The biggest encoded summary. */
#define CERVER_SUMMARY_MAX_ENCODED_SIZE		\
	(CERVER_SUMMARY_NAME_SIZE + CERVER_SUMMARY_WELCOME_SIZE + CERVER_SUMMARY_ENCODING_OVERHEAD)

/** @brief The version of the schema of the summary. */
#define CERVER_SUMMARY_VERSION				1

/**
 * @brief The X-macro table of the fields of the summary: the info of a cerver that it sends to its clients.
 *
 * SERIALIZER_DECLARE () makes the struct CerverSummary and the schema cerver_summary_schema from it.
 */
#define CERVER_SUMMARY_FIELDS(T, SCALAR, ENUM, STRING, ARRAY, OBJECT, OBJECTS)								\
	ENUM(T, 1, type, SERIALIZER_REQUIRED, CERVER_TYPE_NONE, CERVER_TYPE_NONE, CERVER_TYPE_BALANCER)		\
	STRING(T, 2, TEXT, name, CERVER_SUMMARY_NAME_SIZE, SERIALIZER_REQUIRED)								\
	STRING(T, 3, TEXT, welcome, CERVER_SUMMARY_WELCOME_SIZE, SERIALIZER_OPTIONAL)							\
	SCALAR(T, 4, BOOL, use_ipv6, SERIALIZER_OPTIONAL, false)												\
	ENUM(T, 5, protocol, SERIALIZER_OPTIONAL, PROTOCOL_TCP, PROTOCOL_TCP, PROTOCOL_UDP)					\
	SCALAR(T, 6, U16, port, SERIALIZER_OPTIONAL, 0)														\
	SCALAR(T, 7, BOOL, auth_required, SERIALIZER_OPTIONAL, false)											\
	SCALAR(T, 8, BOOL, uses_sessions, SERIALIZER_OPTIONAL, false)

SERIALIZER_DECLARE (CerverSummary, cerver_summary, CERVER_SUMMARY_FIELDS)

/**
 * @brief Creates the report of a summary.
 *
 * @param[in] summary the summary, that comes from the network already validated by its schema
 * @return the new report, released with cerver_report_delete (); NULL for a NULL summary or if it could not be
 * allocated
 * @note For the internal methods of cerver.
 */
CERVER_PRIVATE CerverReport *cerver_deserialize (
	const CerverSummary *summary
);

/**
 * @brief Creates the info packet of a cerver, with its summary, ready to be sent.
 *
 * @param[in] cerver the cerver
 * @return the new packet, NULL for a NULL cerver or if it could not be created
 * @note For the internal methods of cerver.
 */
CERVER_PRIVATE struct _Packet *cerver_packet_generate (
	Cerver *cerver
);

/**
 * @brief The version of the schema of the stats summary.
 * @since 1.9.3
 */
#define CERVER_STATS_SUMMARY_VERSION		1

/**
 * @brief The X-macro table of the fields of the stats summary: the stats of a cerver that it sends to a client that
 * asks for them (client_request_cerver_stats ()), when its stats requests are enabled (cerver_set_stats_requests ()).
 *
 * SERIALIZER_DECLARE () makes the struct CerverStatsSummary and the schema cerver_stats_summary_schema from it.
 * @since 1.9.3
 */
#define CERVER_STATS_SUMMARY_FIELDS(T, SCALAR, ENUM, STRING, ARRAY, OBJECT, OBJECTS)		\
	SCALAR(T, 1, U64, uptime, SERIALIZER_OPTIONAL, 0)											\
	SCALAR(T, 2, U64, connected_clients, SERIALIZER_OPTIONAL, 0)								\
	SCALAR(T, 3, U64, active_connections, SERIALIZER_OPTIONAL, 0)								\
	SCALAR(T, 4, U64, total_clients, SERIALIZER_OPTIONAL, 0)									\
	SCALAR(T, 5, U64, received_packets, SERIALIZER_OPTIONAL, 0)								\
	SCALAR(T, 6, U64, received_bytes, SERIALIZER_OPTIONAL, 0)									\
	SCALAR(T, 7, U64, sent_packets, SERIALIZER_OPTIONAL, 0)									\
	SCALAR(T, 8, U64, sent_bytes, SERIALIZER_OPTIONAL, 0)

SERIALIZER_DECLARE (CerverStatsSummary, cerver_stats_summary, CERVER_STATS_SUMMARY_FIELDS)

/**
 * @brief Creates the stats packet of a cerver, with the summary of its stats, ready to be sent.
 *
 * The uptime is the seconds since the cerver started; the counters are the ones of its CerverStats.
 *
 * @param[in] cerver the cerver
 * @return the new packet, NULL for a NULL cerver or if it could not be created
 * @note For the internal methods of cerver.
 * @since 1.9.3
 */
CERVER_PRIVATE struct _Packet *cerver_stats_packet_generate (
	const Cerver *cerver
);

/**
 * @brief The X-macro table of the fields of the stats summary that a stats request can ask for: the bit, the name and
 * the field of CerverStatsSummary.
 * @since 1.9.4
 */
#define CERVER_STATS_FIELD_MAP(XX)									\
	XX(0,	UPTIME,					uptime)							\
	XX(1,	CONNECTED_CLIENTS,		connected_clients)				\
	XX(2,	ACTIVE_CONNECTIONS,		active_connections)				\
	XX(3,	TOTAL_CLIENTS,			total_clients)					\
	XX(4,	RECEIVED_PACKETS,		received_packets)				\
	XX(5,	RECEIVED_BYTES,			received_bytes)					\
	XX(6,	SENT_PACKETS,			sent_packets)					\
	XX(7,	SENT_BYTES,				sent_bytes)

/**
 * @brief The fields of the stats summary, one `CERVER_STATS_FIELD_<name>` bit for each row of
 * #CERVER_STATS_FIELD_MAP, to ask for some of them with client_request_cerver_stats_with_fields ().
 * @since 1.9.4
 */
typedef enum CerverStatsField {

	#define XX(bit, name, field) CERVER_STATS_FIELD_##name = (1 << bit),
	CERVER_STATS_FIELD_MAP (XX)
	#undef XX

} CerverStatsField;

/**
 * @brief Adds the bit of a row of #CERVER_STATS_FIELD_MAP to #CERVER_STATS_FIELD_ALL.
 *
 * @param bit the bit of the field
 * @param name the name of the field
 * @param field the field of CerverStatsSummary
 * @since 1.9.4
 */
#define CERVER_STATS_FIELD_BIT(bit, name, field) | CERVER_STATS_FIELD_##name

/**
 * @brief Every field of the stats summary, what client_request_cerver_stats () asks for.
 * @since 1.9.4
 */
#define CERVER_STATS_FIELD_ALL				((u64) (0 CERVER_STATS_FIELD_MAP (CERVER_STATS_FIELD_BIT)))

/**
 * @brief The version of the schema of the stats request.
 * @since 1.9.4
 */
#define CERVER_STATS_REQUEST_VERSION		1

/**
 * @brief The X-macro table of the fields of the stats request: the CerverStatsField bits of the fields of the
 * summary that the client asks for (client_request_cerver_stats_with_fields ()).
 *
 * SERIALIZER_DECLARE () makes the struct CerverStatsRequest and the schema cerver_stats_request_schema from it. A
 * request without data asks for every field, like the ones of the 1.9.3.
 * @since 1.9.4
 */
#define CERVER_STATS_REQUEST_FIELDS(T, SCALAR, ENUM, STRING, ARRAY, OBJECT, OBJECTS)		\
	SCALAR(T, 1, U64, fields, SERIALIZER_REQUIRED, 0)

SERIALIZER_DECLARE (CerverStatsRequest, cerver_stats_request, CERVER_STATS_REQUEST_FIELDS)

/**
 * @brief Creates the stats packet of a cerver with only some fields of the summary of its stats, ready to be sent.
 *
 * The fields that were not asked for are 0, the summary keeps its schema.
 *
 * @param[in] cerver the cerver
 * @param[in] fields the CerverStatsField bits of the fields, #CERVER_STATS_FIELD_ALL for every one
 * @return the new packet, NULL for a NULL cerver or if it could not be created
 * @note For the internal methods of cerver.
 * @since 1.9.4
 */
CERVER_PRIVATE struct _Packet *cerver_stats_packet_generate_with_fields (
	const Cerver *cerver, const u64 fields
);

/** @} */

#ifdef __cplusplus
}
#endif

#endif
