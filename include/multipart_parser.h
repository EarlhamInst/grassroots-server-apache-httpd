/*
** Copyright 2014-2026 The Earlham Institute
**
** Licensed under the Apache License, Version 2.0 (the "License");
** you may not use this file except in compliance with the License.
** You may obtain a copy of the License at
**
**     http://www.apache.org/licenses/LICENSE-2.0
**
** Unless required by applicable law or agreed to in writing, software
** distributed under the License is distributed on an "AS IS" BASIS,
** WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
** See the License for the specific language governing permissions and
** limitations under the License.
*/

/**
 * @file
 * @brief A streaming parser for multipart/form-data request bodies (RFC 7578).
 *
 * The parser has no dependencies on httpd or APR so that it can be
 * unit-tested on its own. Data can be fed to it in arbitrarily sized
 * chunks and each part's body is passed to a callback as it arrives,
 * so large uploads never need to be held in memory.
 */

#ifndef MULTIPART_PARSER_H_
#define MULTIPART_PARSER_H_

#include <stddef.h>


#ifdef __cplusplus
extern "C"
{
#endif


/**
 * The headers of a single part of a multipart/form-data body.
 * Any of the members can be <code>NULL</code> if the corresponding
 * header or attribute was not present. These values are only valid
 * for the duration of the part callbacks.
 */
typedef struct MultipartPartHeaders
{
	/** The "name" attribute of the Content-Disposition header. */
	const char *mph_name_s;

	/** The "filename" attribute of the Content-Disposition header. */
	const char *mph_filename_s;

	/** The value of the part's Content-Type header. */
	const char *mph_content_type_s;
} MultipartPartHeaders;


/**
 * The callbacks that the parser uses. Each callback returns 0 to continue
 * or a non-zero value to abort parsing. Any non-zero value is returned
 * from ParseMultipartData () unchanged, so callers can use it to pass back
 * their own error codes. Values between MP_ERROR_FIRST and -1 are reserved
 * for the parser's own errors.
 */
typedef struct MultipartCallbacks
{
	int (*mc_part_begin_fn) (void *data_p, const MultipartPartHeaders *headers_p);

	int (*mc_part_data_fn) (void *data_p, const char *buffer_s, size_t length);

	int (*mc_part_end_fn) (void *data_p);
} MultipartCallbacks;


/** Parsing succeeded / should continue. */
#define MP_OK (0)

/** The data was not valid multipart/form-data. */
#define MP_ERROR_MALFORMED (-1001)

/** A part's header block exceeded MP_MAX_HEADERS_SIZE. */
#define MP_ERROR_HEADERS_TOO_LARGE (-1002)

/** Memory allocation failed. */
#define MP_ERROR_MEMORY (-1003)

/** The body ended before the closing boundary was seen. */
#define MP_ERROR_INCOMPLETE (-1004)

/** The lowest error value used by the parser itself. */
#define MP_ERROR_FIRST (-1004)


/** The maximum size, in bytes, of the header block of a single part. */
#define MP_MAX_HEADERS_SIZE (16384)


typedef struct MultipartParser MultipartParser;


/**
 * Extract the boundary from a multipart Content-Type header value.
 *
 * @param content_type_s The value of the Content-Type header, e.g.
 * <code>multipart/form-data; boundary=----abc</code>
 * @return A newly-allocated copy of the boundary which should be freed
 * with free () or <code>NULL</code> if the content type is not
 * multipart/form-data or has no valid boundary.
 */
char *GetMultipartBoundary (const char *content_type_s);


/**
 * Allocate a new parser.
 *
 * @param boundary_s The boundary from the request's Content-Type header.
 * @param callbacks_p The callbacks to call as the parts are parsed. This is
 * copied so it does not need to remain valid.
 * @param data_p The custom data passed to each callback.
 * @return The new parser or <code>NULL</code> upon error.
 */
MultipartParser *AllocateMultipartParser (const char *boundary_s, const MultipartCallbacks *callbacks_p, void *data_p);


/**
 * Free a parser.
 *
 * @param parser_p The parser to free.
 */
void FreeMultipartParser (MultipartParser *parser_p);


/**
 * Feed a chunk of the request body to the parser.
 *
 * @param parser_p The parser.
 * @param data_s The data.
 * @param length The number of bytes in data_s.
 * @return MP_OK upon success, one of the MP_ERROR_ values upon a parse
 * error, or the non-zero value returned by a callback that aborted. Once
 * an error has been returned, all subsequent calls return that same error.
 */
int ParseMultipartData (MultipartParser *parser_p, const char *data_s, size_t length);


/**
 * Tell the parser that the body is complete.
 *
 * @param parser_p The parser.
 * @return MP_OK if the closing boundary was reached, MP_ERROR_INCOMPLETE
 * if it was not, or any error that occurred earlier.
 */
int FinishMultipartParsing (MultipartParser *parser_p);


#ifdef __cplusplus
}
#endif

#endif /* MULTIPART_PARSER_H_ */
