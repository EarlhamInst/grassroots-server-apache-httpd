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

/*
 * multipart_parser.c
 *
 * A streaming multipart/form-data parser. Incoming data is appended to an
 * internal buffer which is then consumed as far as possible. The stream is
 * treated as if it were prefixed with CRLF so that every boundary, including
 * the first, can be found by searching for "CRLF--boundary". While in a part's
 * body, all but the last (delimiter length - 1) bytes of the buffer can be
 * passed on, since a delimiter cannot start before that point, so the buffer
 * never grows much beyond the size of the chunks being fed in.
 */

#include <stdbool.h>
#include <stdlib.h>
#include <string.h>
#include <ctype.h>

#include "multipart_parser.h"


/* RFC 2046 limits boundaries to 70 characters */
#define MP_MAX_BOUNDARY_LENGTH (70)

/* Maximum length of the remainder of the line after a boundary */
#define MP_MAX_BOUNDARY_LINE_PADDING (256)


typedef enum
{
	MPS_PREAMBLE,
	MPS_AFTER_DELIMITER,
	MPS_HEADERS,
	MPS_BODY,
	MPS_DONE,
	MPS_ERROR
} MultipartParserState;


struct MultipartParser
{
	MultipartCallbacks mp_callbacks;

	void *mp_data_p;

	/* "\r\n--" followed by the boundary */
	char *mp_delimiter_s;
	size_t mp_delimiter_length;

	char *mp_buffer_s;
	size_t mp_buffer_length;
	size_t mp_buffer_capacity;

	MultipartParserState mp_state;

	int mp_error;

	/* the current part's headers */
	char *mp_name_s;
	char *mp_filename_s;
	char *mp_content_type_s;
};


static int ProcessBuffer (MultipartParser *parser_p);

static const char *FindBytes (const char *haystack_s, size_t haystack_length, const char *needle_s, size_t needle_length);

static void ConsumeBuffer (MultipartParser *parser_p, size_t length);

static bool AppendToBuffer (MultipartParser *parser_p, const char *data_s, size_t length);

static int ParseHeaders (MultipartParser *parser_p, const char *headers_s, size_t length);

static void ClearPartHeaders (MultipartParser *parser_p);

static char *CopyRange (const char *start_s, const char *end_s);

static const char *SkipWhitespace (const char *start_s, const char *end_s);

static bool MatchesIgnoringCase (const char *start_s, const char *end_s, const char *value_s);

static const char *GetParameterValue (const char *params_s, const char *end_s, const char *key_s, char **value_ss);

static bool IsValidBoundary (const char *boundary_s);

static int SetError (MultipartParser *parser_p, int error);


/**********************************/
/********** API METHODS ***********/
/**********************************/


char *GetMultipartBoundary (const char *content_type_s)
{
	char *boundary_s = NULL;

	if (content_type_s)
		{
			const char *end_s = content_type_s + strlen (content_type_s);
			const char *start_s = SkipWhitespace (content_type_s, end_s);
			const char *type_end_s = start_s;

			while ((type_end_s < end_s) && (*type_end_s != ';') && (!isspace ((unsigned char) *type_end_s)))
				{
					++ type_end_s;
				}

			if (MatchesIgnoringCase (start_s, type_end_s, "multipart/form-data"))
				{
					if (GetParameterValue (type_end_s, end_s, "boundary", &boundary_s))
						{
							if (!IsValidBoundary (boundary_s))
								{
									free (boundary_s);
									boundary_s = NULL;
								}
						}
				}
		}

	return boundary_s;
}


MultipartParser *AllocateMultipartParser (const char *boundary_s, const MultipartCallbacks *callbacks_p, void *data_p)
{
	if (boundary_s && callbacks_p && IsValidBoundary (boundary_s))
		{
			MultipartParser *parser_p = (MultipartParser *) calloc (1, sizeof (MultipartParser));

			if (parser_p)
				{
					const size_t boundary_length = strlen (boundary_s);

					parser_p -> mp_delimiter_length = 4 + boundary_length;
					parser_p -> mp_delimiter_s = (char *) malloc (parser_p -> mp_delimiter_length + 1);

					if (parser_p -> mp_delimiter_s)
						{
							memcpy (parser_p -> mp_delimiter_s, "\r\n--", 4);
							memcpy (parser_p -> mp_delimiter_s + 4, boundary_s, boundary_length + 1);

							parser_p -> mp_callbacks = *callbacks_p;
							parser_p -> mp_data_p = data_p;
							parser_p -> mp_state = MPS_PREAMBLE;
							parser_p -> mp_error = MP_OK;

							/* Treat the stream as starting with a CRLF so the first boundary matches the delimiter */
							if (AppendToBuffer (parser_p, "\r\n", 2))
								{
									return parser_p;
								}

							free (parser_p -> mp_delimiter_s);
						}

					free (parser_p);
				}
		}

	return NULL;
}


void FreeMultipartParser (MultipartParser *parser_p)
{
	if (parser_p)
		{
			ClearPartHeaders (parser_p);

			if (parser_p -> mp_buffer_s)
				{
					free (parser_p -> mp_buffer_s);
				}

			free (parser_p -> mp_delimiter_s);
			free (parser_p);
		}
}


int ParseMultipartData (MultipartParser *parser_p, const char *data_s, size_t length)
{
	if (parser_p -> mp_state == MPS_ERROR)
		{
			return parser_p -> mp_error;
		}

	if (parser_p -> mp_state == MPS_DONE)
		{
			/* Ignore any epilogue */
			return MP_OK;
		}

	if (length > 0)
		{
			if (!AppendToBuffer (parser_p, data_s, length))
				{
					return SetError (parser_p, MP_ERROR_MEMORY);
				}
		}

	return ProcessBuffer (parser_p);
}


int FinishMultipartParsing (MultipartParser *parser_p)
{
	if (parser_p -> mp_state == MPS_ERROR)
		{
			return parser_p -> mp_error;
		}

	if (parser_p -> mp_state != MPS_DONE)
		{
			return SetError (parser_p, MP_ERROR_INCOMPLETE);
		}

	return MP_OK;
}


/**********************************/
/******** STATIC FUNCTIONS ********/
/**********************************/


static int ProcessBuffer (MultipartParser *parser_p)
{
	int res = MP_OK;
	bool loop_flag = true;

	while (loop_flag && (res == MP_OK))
		{
			const char *buffer_s = parser_p -> mp_buffer_s;
			const size_t length = parser_p -> mp_buffer_length;

			switch (parser_p -> mp_state)
				{
					case MPS_PREAMBLE:
						{
							const char *delimiter_s = FindBytes (buffer_s, length, parser_p -> mp_delimiter_s, parser_p -> mp_delimiter_length);

							if (delimiter_s)
								{
									ConsumeBuffer (parser_p, (delimiter_s - buffer_s) + parser_p -> mp_delimiter_length);
									parser_p -> mp_state = MPS_AFTER_DELIMITER;
								}
							else
								{
									/* Discard everything that cannot be the start of the delimiter */
									if (length >= parser_p -> mp_delimiter_length)
										{
											ConsumeBuffer (parser_p, length - (parser_p -> mp_delimiter_length - 1));
										}

									loop_flag = false;
								}
						}
						break;

					case MPS_AFTER_DELIMITER:
						{
							if (length < 2)
								{
									loop_flag = false;
								}
							else if ((buffer_s [0] == '-') && (buffer_s [1] == '-'))
								{
									/* the closing delimiter, anything after it is an epilogue */
									ConsumeBuffer (parser_p, length);
									parser_p -> mp_state = MPS_DONE;
									loop_flag = false;
								}
							else
								{
									const char *crlf_s = FindBytes (buffer_s, length, "\r\n", 2);

									if (crlf_s)
										{
											/* Only linear whitespace ("transport padding") may come between the boundary and the CRLF */
											const char *c_s = buffer_s;

											while ((c_s < crlf_s) && ((*c_s == ' ') || (*c_s == '\t')))
												{
													++ c_s;
												}

											if (c_s == crlf_s)
												{
													ConsumeBuffer (parser_p, (crlf_s - buffer_s) + 2);
													parser_p -> mp_state = MPS_HEADERS;
												}
											else
												{
													res = SetError (parser_p, MP_ERROR_MALFORMED);
												}
										}
									else if (length > MP_MAX_BOUNDARY_LINE_PADDING)
										{
											res = SetError (parser_p, MP_ERROR_MALFORMED);
										}
									else
										{
											loop_flag = false;
										}
								}
						}
						break;

					case MPS_HEADERS:
						{
							const char *headers_end_s = NULL;
							size_t headers_length = 0;
							size_t consumed_length = 0;

							if ((length >= 2) && (buffer_s [0] == '\r') && (buffer_s [1] == '\n'))
								{
									/* A part with no headers */
									headers_end_s = buffer_s;
									consumed_length = 2;
								}
							else
								{
									headers_end_s = FindBytes (buffer_s, length, "\r\n\r\n", 4);

									if (headers_end_s)
										{
											headers_length = headers_end_s - buffer_s;
											consumed_length = headers_length + 4;
										}
								}

							if (headers_end_s)
								{
									if (headers_length <= MP_MAX_HEADERS_SIZE)
										{
											res = ParseHeaders (parser_p, buffer_s, headers_length);

											if (res == MP_OK)
												{
													ConsumeBuffer (parser_p, consumed_length);
													parser_p -> mp_state = MPS_BODY;

													if (parser_p -> mp_callbacks.mc_part_begin_fn)
														{
															MultipartPartHeaders headers;

															headers.mph_name_s = parser_p -> mp_name_s;
															headers.mph_filename_s = parser_p -> mp_filename_s;
															headers.mph_content_type_s = parser_p -> mp_content_type_s;

															res = SetError (parser_p, parser_p -> mp_callbacks.mc_part_begin_fn (parser_p -> mp_data_p, &headers));
														}
												}
											else
												{
													res = SetError (parser_p, res);
												}
										}
									else
										{
											res = SetError (parser_p, MP_ERROR_HEADERS_TOO_LARGE);
										}
								}
							else if (length > MP_MAX_HEADERS_SIZE + 4)
								{
									res = SetError (parser_p, MP_ERROR_HEADERS_TOO_LARGE);
								}
							else
								{
									loop_flag = false;
								}
						}
						break;

					case MPS_BODY:
						{
							const char *delimiter_s = FindBytes (buffer_s, length, parser_p -> mp_delimiter_s, parser_p -> mp_delimiter_length);
							size_t data_length;

							if (delimiter_s)
								{
									data_length = delimiter_s - buffer_s;
								}
							else if (length >= parser_p -> mp_delimiter_length)
								{
									/* Keep back anything that might be the start of a delimiter */
									data_length = length - (parser_p -> mp_delimiter_length - 1);
								}
							else
								{
									data_length = 0;
								}

							if ((data_length > 0) && (parser_p -> mp_callbacks.mc_part_data_fn))
								{
									res = SetError (parser_p, parser_p -> mp_callbacks.mc_part_data_fn (parser_p -> mp_data_p, buffer_s, data_length));
								}

							if (res == MP_OK)
								{
									if (delimiter_s)
										{
											ConsumeBuffer (parser_p, data_length + parser_p -> mp_delimiter_length);
											parser_p -> mp_state = MPS_AFTER_DELIMITER;

											if (parser_p -> mp_callbacks.mc_part_end_fn)
												{
													res = SetError (parser_p, parser_p -> mp_callbacks.mc_part_end_fn (parser_p -> mp_data_p));
												}

											ClearPartHeaders (parser_p);
										}
									else
										{
											ConsumeBuffer (parser_p, data_length);
											loop_flag = false;
										}
								}
						}
						break;

					case MPS_DONE:
						ConsumeBuffer (parser_p, length);
						loop_flag = false;
						break;

					case MPS_ERROR:
					default:
						res = parser_p -> mp_error;
						loop_flag = false;
						break;
				}
		}

	return res;
}


static int SetError (MultipartParser *parser_p, int error)
{
	if (error != MP_OK)
		{
			parser_p -> mp_state = MPS_ERROR;
			parser_p -> mp_error = error;
		}

	return error;
}


static const char *FindBytes (const char *haystack_s, size_t haystack_length, const char *needle_s, size_t needle_length)
{
	if (needle_length <= haystack_length)
		{
			const char *last_s = haystack_s + (haystack_length - needle_length);
			const char *c_s = haystack_s;

			while (c_s <= last_s)
				{
					c_s = (const char *) memchr (c_s, *needle_s, (last_s - c_s) + 1);

					if (c_s)
						{
							if (memcmp (c_s, needle_s, needle_length) == 0)
								{
									return c_s;
								}

							++ c_s;
						}
					else
						{
							return NULL;
						}
				}
		}

	return NULL;
}


static void ConsumeBuffer (MultipartParser *parser_p, size_t length)
{
	if (length >= parser_p -> mp_buffer_length)
		{
			parser_p -> mp_buffer_length = 0;
		}
	else if (length > 0)
		{
			parser_p -> mp_buffer_length -= length;
			memmove (parser_p -> mp_buffer_s, parser_p -> mp_buffer_s + length, parser_p -> mp_buffer_length);
		}
}


static bool AppendToBuffer (MultipartParser *parser_p, const char *data_s, size_t length)
{
	const size_t required_length = parser_p -> mp_buffer_length + length;

	if (required_length > parser_p -> mp_buffer_capacity)
		{
			size_t new_capacity = parser_p -> mp_buffer_capacity ? parser_p -> mp_buffer_capacity : 1024;
			char *new_buffer_s;

			while (new_capacity < required_length)
				{
					new_capacity <<= 1;
				}

			new_buffer_s = (char *) realloc (parser_p -> mp_buffer_s, new_capacity);

			if (!new_buffer_s)
				{
					return false;
				}

			parser_p -> mp_buffer_s = new_buffer_s;
			parser_p -> mp_buffer_capacity = new_capacity;
		}

	memcpy (parser_p -> mp_buffer_s + parser_p -> mp_buffer_length, data_s, length);
	parser_p -> mp_buffer_length = required_length;

	return true;
}


static int ParseHeaders (MultipartParser *parser_p, const char *headers_s, size_t length)
{
	const char *end_s = headers_s + length;
	const char *line_s = headers_s;

	ClearPartHeaders (parser_p);

	while (line_s < end_s)
		{
			const char *line_end_s = FindBytes (line_s, end_s - line_s, "\r\n", 2);
			const char *colon_s;

			if (!line_end_s)
				{
					line_end_s = end_s;
				}

			colon_s = (const char *) memchr (line_s, ':', line_end_s - line_s);

			if (colon_s)
				{
					const char *name_end_s = colon_s;
					const char *value_s = SkipWhitespace (colon_s + 1, line_end_s);
					const char *value_end_s = line_end_s;

					while ((name_end_s > line_s) && isspace ((unsigned char) * (name_end_s - 1)))
						{
							-- name_end_s;
						}

					while ((value_end_s > value_s) && isspace ((unsigned char) * (value_end_s - 1)))
						{
							-- value_end_s;
						}

					if (MatchesIgnoringCase (line_s, name_end_s, "Content-Disposition"))
						{
							const char *type_end_s = value_s;

							while ((type_end_s < value_end_s) && (*type_end_s != ';') && (!isspace ((unsigned char) *type_end_s)))
								{
									++ type_end_s;
								}

							if (!MatchesIgnoringCase (value_s, type_end_s, "form-data"))
								{
									return MP_ERROR_MALFORMED;
								}

							if (parser_p -> mp_name_s || parser_p -> mp_filename_s)
								{
									/* duplicate Content-Disposition header */
									return MP_ERROR_MALFORMED;
								}

							if (!GetParameterValue (type_end_s, value_end_s, "name", & (parser_p -> mp_name_s)))
								{
									return MP_ERROR_MEMORY;
								}

							if (!GetParameterValue (type_end_s, value_end_s, "filename", & (parser_p -> mp_filename_s)))
								{
									return MP_ERROR_MEMORY;
								}
						}
					else if (MatchesIgnoringCase (line_s, name_end_s, "Content-Type"))
						{
							if (parser_p -> mp_content_type_s)
								{
									return MP_ERROR_MALFORMED;
								}

							parser_p -> mp_content_type_s = CopyRange (value_s, value_end_s);

							if (!parser_p -> mp_content_type_s)
								{
									return MP_ERROR_MEMORY;
								}
						}
				}
			else if (line_end_s > line_s)
				{
					/* A non-empty header line without a colon */
					return MP_ERROR_MALFORMED;
				}

			line_s = line_end_s + 2;
		}

	return MP_OK;
}


/*
 * Find the value of the given key within a list of
 * "; key=value" or "; key="quoted value"" parameters.
 *
 * Returns false only upon memory allocation failure. If the key is not
 * found, *value_ss is left as NULL.
 */
static const char *GetParameterValue (const char *params_s, const char *end_s, const char *key_s, char **value_ss)
{
	const char *c_s = params_s;

	*value_ss = NULL;

	while (c_s < end_s)
		{
			const char *param_key_s;
			const char *param_key_end_s;

			/* move to the start of the next parameter */
			while ((c_s < end_s) && (*c_s != ';'))
				{
					if (*c_s == '"')
						{
							/* skip over a stray quoted string */
							++ c_s;

							while ((c_s < end_s) && (*c_s != '"'))
								{
									if ((*c_s == '\\') && (c_s + 1 < end_s))
										{
											++ c_s;
										}

									++ c_s;
								}
						}

					if (c_s < end_s)
						{
							++ c_s;
						}
				}

			if (c_s >= end_s)
				{
					break;
				}

			/* skip the ';' */
			c_s = SkipWhitespace (c_s + 1, end_s);
			param_key_s = c_s;

			while ((c_s < end_s) && (*c_s != '=') && (*c_s != ';') && (!isspace ((unsigned char) *c_s)))
				{
					++ c_s;
				}

			param_key_end_s = c_s;
			c_s = SkipWhitespace (c_s, end_s);

			if ((c_s < end_s) && (*c_s == '='))
				{
					c_s = SkipWhitespace (c_s + 1, end_s);

					if (MatchesIgnoringCase (param_key_s, param_key_end_s, key_s))
						{
							if ((c_s < end_s) && (*c_s == '"'))
								{
									/* quoted-string, removing any backslash escapes */
									char *value_s = (char *) malloc ((end_s - c_s) + 1);

									if (value_s)
										{
											char *dest_s = value_s;

											++ c_s;

											while ((c_s < end_s) && (*c_s != '"'))
												{
													if ((*c_s == '\\') && (c_s + 1 < end_s))
														{
															++ c_s;
														}

													*dest_s = *c_s;
													++ dest_s;
													++ c_s;
												}

											*dest_s = '\0';
											*value_ss = value_s;
										}
									else
										{
											return NULL;
										}
								}
							else
								{
									const char *value_start_s = c_s;

									while ((c_s < end_s) && (*c_s != ';') && (!isspace ((unsigned char) *c_s)))
										{
											++ c_s;
										}

									*value_ss = CopyRange (value_start_s, c_s);

									if (! (*value_ss))
										{
											return NULL;
										}
								}

							return end_s;
						}
				}
		}

	/* Not found, which isn't an error */
	return end_s;
}


static bool IsValidBoundary (const char *boundary_s)
{
	/* RFC 2046 bchars */
	static const char * const s_allowed_s = "'()+_,-./:=? ";
	size_t length = 0;
	const char *c_s;

	if (!boundary_s)
		{
			return false;
		}

	for (c_s = boundary_s; *c_s != '\0'; ++ c_s, ++ length)
		{
			if (!isalnum ((unsigned char) *c_s) && !strchr (s_allowed_s, *c_s))
				{
					return false;
				}
		}

	/* a boundary must not be empty, must be at most 70 characters and must not end with a space */
	return ((length > 0) && (length <= MP_MAX_BOUNDARY_LENGTH) && (boundary_s [length - 1] != ' '));
}


static void ClearPartHeaders (MultipartParser *parser_p)
{
	if (parser_p -> mp_name_s)
		{
			free (parser_p -> mp_name_s);
			parser_p -> mp_name_s = NULL;
		}

	if (parser_p -> mp_filename_s)
		{
			free (parser_p -> mp_filename_s);
			parser_p -> mp_filename_s = NULL;
		}

	if (parser_p -> mp_content_type_s)
		{
			free (parser_p -> mp_content_type_s);
			parser_p -> mp_content_type_s = NULL;
		}
}


static char *CopyRange (const char *start_s, const char *end_s)
{
	const size_t length = end_s - start_s;
	char *copy_s = (char *) malloc (length + 1);

	if (copy_s)
		{
			memcpy (copy_s, start_s, length);
			copy_s [length] = '\0';
		}

	return copy_s;
}


static const char *SkipWhitespace (const char *start_s, const char *end_s)
{
	while ((start_s < end_s) && isspace ((unsigned char) *start_s))
		{
			++ start_s;
		}

	return start_s;
}


static bool MatchesIgnoringCase (const char *start_s, const char *end_s, const char *value_s)
{
	const size_t length = end_s - start_s;

	if (strlen (value_s) == length)
		{
			size_t i;

			for (i = 0; i < length; ++ i)
				{
					if (tolower ((unsigned char) start_s [i]) != tolower ((unsigned char) value_s [i]))
						{
							return false;
						}
				}

			return true;
		}

	return false;
}
