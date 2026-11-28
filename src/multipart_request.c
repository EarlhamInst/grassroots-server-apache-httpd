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
 * multipart_request.c
 *
 * Reads multipart/form-data Grassroots requests, saving the uploaded files
 * and substituting their paths into the JSON request.
 */

#include <errno.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <unistd.h>

#include "multipart_request.h"
#include "multipart_parser.h"

#include "httpd.h"
#include "http_log.h"
#include "http_protocol.h"
#include "util_filter.h"

#include "apr_buckets.h"
#include "apr_file_info.h"
#include "apr_file_io.h"
#include "apr_time.h"
#include "apr_strings.h"
#include "apr_tables.h"

#include "schema_keys.h"
#include "data_resource.h"


#ifdef APLOG_USE_MODULE
APLOG_USE_MODULE (grassroots);
#endif


/** The maximum size of the JSON request part. */
#define MAX_JSON_PART_SIZE (64 * 1024 * 1024)

/** The maximum length of an upload part's name. */
#define MAX_PART_NAME_LENGTH (256)

/** The maximum length of the sanitised filename used on disk. */
#define MAX_SAVED_FILENAME_LENGTH (128)


typedef struct UploadedFile
{
	/** The name of the form part. */
	const char *uf_part_name_s;

	/** The filename that the client sent, which may be NULL. This is never used for the saved file's path. */
	const char *uf_client_filename_s;

	/** The path of the saved file. */
	const char *uf_path_s;

	/** The size of the saved file in bytes. */
	apr_off_t uf_size;

	/** Has a placeholder in the JSON request referred to this file? */
	bool uf_referenced_flag;
} UploadedFile;


typedef enum
{
	PK_IGNORE,
	PK_JSON,
	PK_FILE
} PartKind;


typedef struct MultipartContext
{
	request_rec *mc_req_p;

	const char *mc_uploads_path_s;

	/** The unique directory for this request's uploads, created when the first file arrives. */
	char *mc_request_dir_s;

	apr_off_t mc_max_upload_size;

	apr_off_t mc_total_upload_size;

	/** The UploadedFiles */
	apr_array_header_t *mc_uploads_p;

	PartKind mc_current_kind;

	apr_file_t *mc_current_file_p;

	UploadedFile *mc_current_upload_p;

	char *mc_json_s;

	size_t mc_json_length;

	size_t mc_json_capacity;

	bool mc_json_seen_flag;
} MultipartContext;


static int OnPartBegin (void *data_p, const MultipartPartHeaders *headers_p);

static int OnPartData (void *data_p, const char *buffer_s, size_t length);

static int OnPartEnd (void *data_p);

static int ReadAndParseBody (request_rec *req_p, MultipartParser *parser_p);

static int GetHTTPStatusForParserResult (request_rec *req_p, int res);

static bool CreateRequestDirectory (MultipartContext *context_p);

static const char *GetSanitisedFilename (apr_pool_t *pool_p, const char *client_filename_s);

static UploadedFile *FindUpload (MultipartContext *context_p, const char *part_name_s);

static int ReplaceUploadPlaceholders (json_t *value_p, MultipartContext *context_p);

static int ReplaceCurrentValue (json_t *parent_p, const char *key_s, json_t *current_value_p, MultipartContext *context_p);

static int ReplaceUploadValue (json_t *value_p, MultipartContext *context_p, json_t **new_value_pp, UploadedFile **upload_pp);

static UploadedFile *GetUploadForPlaceholder (json_t *value_p, MultipartContext *context_p, int *res_p);

static int GetPathForPreviousUpload (const json_t *value_p, MultipartContext *context_p, const char **path_ss);

static bool IsValidPreviousUploadReference (const char *reference_s);

static bool IsSafePathComponent (const char *start_s, const size_t length);

static const char *GetUploadReference (apr_pool_t *pool_p, const char *path_s);

static json_t *GetUploadsAsJSON (MultipartContext *context_p);

static void RemoveUploads (MultipartContext *context_p, bool only_unreferenced_flag);


/**********************************/
/********** API METHODS ***********/
/**********************************/


bool IsMultipartRequest (request_rec *req_p)
{
	const char *content_type_s = apr_table_get (req_p -> headers_in, "Content-Type");

	if (content_type_s)
		{
			static const char * const s_multipart_s = "multipart/form-data";

			while ((*content_type_s == ' ') || (*content_type_s == '\t'))
				{
					++ content_type_s;
				}

			return (strncasecmp (content_type_s, s_multipart_s, strlen (s_multipart_s)) == 0);
		}

	return false;
}


int GetMultipartRequestAsJSON (request_rec *req_p, const char *uploads_path_s, apr_off_t max_upload_size, json_t **json_pp, json_t **uploads_pp)
{
	int res = OK;
	char *boundary_s = NULL;

	*json_pp = NULL;

	if (uploads_pp)
		{
			*uploads_pp = NULL;
		}

	if (!uploads_path_s)
		{
			ap_log_rerror (APLOG_MARK, APLOG_ERR, 0, req_p, "multipart request received for \"%s\" but GrassrootsUploadsPath is not set so file uploads are disabled", req_p -> uri);
			return HTTP_UNSUPPORTED_MEDIA_TYPE;
		}

	boundary_s = GetMultipartBoundary (apr_table_get (req_p -> headers_in, "Content-Type"));

	if (boundary_s)
		{
			MultipartContext context;
			MultipartCallbacks callbacks;
			MultipartParser *parser_p = NULL;

			memset (&context, 0, sizeof (context));
			context.mc_req_p = req_p;
			context.mc_uploads_path_s = uploads_path_s;
			context.mc_max_upload_size = max_upload_size;
			context.mc_current_kind = PK_IGNORE;
			context.mc_uploads_p = apr_array_make (req_p -> pool, 4, sizeof (UploadedFile));

			callbacks.mc_part_begin_fn = OnPartBegin;
			callbacks.mc_part_data_fn = OnPartData;
			callbacks.mc_part_end_fn = OnPartEnd;

			parser_p = AllocateMultipartParser (boundary_s, &callbacks, &context);

			if (parser_p)
				{
					res = ReadAndParseBody (req_p, parser_p);

					if (res == OK)
						{
							res = GetHTTPStatusForParserResult (req_p, FinishMultipartParsing (parser_p));
						}

					FreeMultipartParser (parser_p);
				}
			else
				{
					ap_log_rerror (APLOG_MARK, APLOG_ERR, 0, req_p, "failed to allocate multipart parser");
					res = HTTP_INTERNAL_SERVER_ERROR;
				}

			if (context.mc_current_file_p)
				{
					/* We stopped part way through a file */
					apr_file_close (context.mc_current_file_p);
					context.mc_current_file_p = NULL;
				}

			if (res == OK)
				{
					if (context.mc_json_seen_flag)
						{
							json_error_t err;
							json_t *json_p = json_loadb (context.mc_json_s ? context.mc_json_s : "", context.mc_json_length, 0, &err);

							if (json_p)
								{
									res = ReplaceUploadPlaceholders (json_p, &context);

									if (res == OK)
										{
											*json_pp = json_p;

											if (uploads_pp)
												{
													*uploads_pp = GetUploadsAsJSON (&context);
												}
										}
									else
										{
											json_decref (json_p);
										}
								}
							else
								{
									ap_log_rerror (APLOG_MARK, APLOG_ERR, 0, req_p, "failed to parse \"%s\" part as JSON: %s at line %d column %d", MULTIPART_JSON_PART_NAME_S, err.text, err.line, err.column);
									res = HTTP_BAD_REQUEST;
								}
						}
					else
						{
							ap_log_rerror (APLOG_MARK, APLOG_ERR, 0, req_p, "multipart request has no \"%s\" part", MULTIPART_JSON_PART_NAME_S);
							res = HTTP_BAD_REQUEST;
						}
				}

			/*
			 * On success, delete any files that the request didn't use,
			 * otherwise delete them all.
			 */
			RemoveUploads (&context, (res == OK));

			if (context.mc_json_s)
				{
					free (context.mc_json_s);
				}

			free (boundary_s);
		}
	else
		{
			ap_log_rerror (APLOG_MARK, APLOG_ERR, 0, req_p, "multipart request has a missing or invalid boundary in its Content-Type \"%s\"", apr_table_get (req_p -> headers_in, "Content-Type"));
			res = HTTP_BAD_REQUEST;
		}

	return res;
}


/**********************************/
/******** STATIC FUNCTIONS ********/
/**********************************/


static int ReadAndParseBody (request_rec *req_p, MultipartParser *parser_p)
{
	int res = OK;
	bool eos_flag = false;
	apr_bucket_brigade *bb_p = apr_brigade_create (req_p -> pool, req_p -> connection -> bucket_alloc);

	if (!bb_p)
		{
			return HTTP_INTERNAL_SERVER_ERROR;
		}

	while ((!eos_flag) && (res == OK))
		{
			apr_bucket *bucket_p;
			apr_status_t status = ap_get_brigade (req_p -> input_filters, bb_p, AP_MODE_READBYTES, APR_BLOCK_READ, HUGE_STRING_LEN);

			if (status != APR_SUCCESS)
				{
					/*
					 * If LimitRequestBody was exceeded, this is AP_FILTER_ERROR as the
					 * 413 response has already been sent by the input filter.
					 */
					res = ap_map_http_request_error (status, HTTP_BAD_REQUEST);

					if (res != AP_FILTER_ERROR)
						{
							ap_log_rerror (APLOG_MARK, APLOG_ERR, status, req_p, "failed to read multipart request body");
						}

					break;
				}

			for (bucket_p = APR_BRIGADE_FIRST (bb_p); (bucket_p != APR_BRIGADE_SENTINEL (bb_p)) && (res == OK); bucket_p = APR_BUCKET_NEXT (bucket_p))
				{
					if (APR_BUCKET_IS_EOS (bucket_p))
						{
							eos_flag = true;
							break;
						}

					if (!APR_BUCKET_IS_METADATA (bucket_p))
						{
							const char *data_s = NULL;
							apr_size_t length = 0;

							status = apr_bucket_read (bucket_p, &data_s, &length, APR_BLOCK_READ);

							if (status == APR_SUCCESS)
								{
									res = GetHTTPStatusForParserResult (req_p, ParseMultipartData (parser_p, data_s, length));
								}
							else
								{
									ap_log_rerror (APLOG_MARK, APLOG_ERR, status, req_p, "failed to read multipart request bucket");
									res = HTTP_BAD_REQUEST;
								}
						}
				}

			apr_brigade_cleanup (bb_p);
		}

	apr_brigade_destroy (bb_p);

	return res;
}


/*
 * The callbacks return HTTP status codes to abort parsing, so these are
 * passed straight through. The parser's own errors are negative.
 */
static int GetHTTPStatusForParserResult (request_rec *req_p, int res)
{
	switch (res)
		{
			case MP_OK:
				return OK;

			case MP_ERROR_MEMORY:
				ap_log_rerror (APLOG_MARK, APLOG_ERR, 0, req_p, "out of memory parsing multipart request");
				return HTTP_INTERNAL_SERVER_ERROR;

			case MP_ERROR_MALFORMED:
				ap_log_rerror (APLOG_MARK, APLOG_ERR, 0, req_p, "malformed multipart request");
				return HTTP_BAD_REQUEST;

			case MP_ERROR_HEADERS_TOO_LARGE:
				ap_log_rerror (APLOG_MARK, APLOG_ERR, 0, req_p, "multipart part headers are larger than %d bytes", MP_MAX_HEADERS_SIZE);
				return HTTP_BAD_REQUEST;

			case MP_ERROR_INCOMPLETE:
				ap_log_rerror (APLOG_MARK, APLOG_ERR, 0, req_p, "multipart request body ended before its closing boundary");
				return HTTP_BAD_REQUEST;

			default:
				/* An HTTP status from one of our callbacks, which will already have been logged */
				return (res > 0) ? res : HTTP_BAD_REQUEST;
		}
}


static int OnPartBegin (void *data_p, const MultipartPartHeaders *headers_p)
{
	MultipartContext *context_p = (MultipartContext *) data_p;
	request_rec *req_p = context_p -> mc_req_p;
	const char *name_s = headers_p -> mph_name_s;

	context_p -> mc_current_kind = PK_IGNORE;

	if ((!name_s) || (*name_s == '\0'))
		{
			ap_log_rerror (APLOG_MARK, APLOG_DEBUG, 0, req_p, "ignoring multipart part without a name");
			return OK;
		}

	if (strcmp (name_s, MULTIPART_JSON_PART_NAME_S) == 0)
		{
			if (context_p -> mc_json_seen_flag)
				{
					ap_log_rerror (APLOG_MARK, APLOG_ERR, 0, req_p, "multipart request has more than one \"%s\" part", MULTIPART_JSON_PART_NAME_S);
					return HTTP_BAD_REQUEST;
				}

			context_p -> mc_json_seen_flag = true;
			context_p -> mc_current_kind = PK_JSON;
		}
	else
		{
			UploadedFile *upload_p;
			apr_status_t status;
			const char *path_s;

			if (strlen (name_s) > MAX_PART_NAME_LENGTH)
				{
					ap_log_rerror (APLOG_MARK, APLOG_ERR, 0, req_p, "multipart part name is longer than %d characters", MAX_PART_NAME_LENGTH);
					return HTTP_BAD_REQUEST;
				}

			if (FindUpload (context_p, name_s))
				{
					ap_log_rerror (APLOG_MARK, APLOG_ERR, 0, req_p, "multipart request has more than one part named \"%s\"", name_s);
					return HTTP_BAD_REQUEST;
				}

			if (!CreateRequestDirectory (context_p))
				{
					return HTTP_INTERNAL_SERVER_ERROR;
				}

			/* The index prefix keeps the names unique within the request's directory */
			path_s = apr_psprintf (req_p -> pool, "%s/%d-%s", context_p -> mc_request_dir_s, context_p -> mc_uploads_p -> nelts, GetSanitisedFilename (req_p -> pool, headers_p -> mph_filename_s));

			status = apr_file_open (& (context_p -> mc_current_file_p), path_s,
															APR_FOPEN_CREATE | APR_FOPEN_WRITE | APR_FOPEN_EXCL | APR_FOPEN_BINARY | APR_FOPEN_BUFFERED,
															APR_FPROT_UREAD | APR_FPROT_UWRITE | APR_FPROT_GREAD,
															req_p -> pool);

			if (status != APR_SUCCESS)
				{
					ap_log_rerror (APLOG_MARK, APLOG_ERR, status, req_p, "failed to create upload file \"%s\"", path_s);
					context_p -> mc_current_file_p = NULL;
					return HTTP_INTERNAL_SERVER_ERROR;
				}

			/* Record the upload straight away so that it gets removed if anything fails */
			upload_p = (UploadedFile *) apr_array_push (context_p -> mc_uploads_p);
			upload_p -> uf_part_name_s = apr_pstrdup (req_p -> pool, name_s);
			upload_p -> uf_client_filename_s = headers_p -> mph_filename_s ? apr_pstrdup (req_p -> pool, headers_p -> mph_filename_s) : NULL;
			upload_p -> uf_path_s = path_s;
			upload_p -> uf_size = 0;
			upload_p -> uf_referenced_flag = false;

			context_p -> mc_current_upload_p = upload_p;
			context_p -> mc_current_kind = PK_FILE;
		}

	return OK;
}


static int OnPartData (void *data_p, const char *buffer_s, size_t length)
{
	MultipartContext *context_p = (MultipartContext *) data_p;
	request_rec *req_p = context_p -> mc_req_p;

	switch (context_p -> mc_current_kind)
		{
			case PK_JSON:
				{
					const size_t required_length = context_p -> mc_json_length + length;

					if (required_length > MAX_JSON_PART_SIZE)
						{
							ap_log_rerror (APLOG_MARK, APLOG_ERR, 0, req_p, "\"%s\" part is larger than %d bytes", MULTIPART_JSON_PART_NAME_S, MAX_JSON_PART_SIZE);
							return HTTP_REQUEST_ENTITY_TOO_LARGE;
						}

					if (required_length > context_p -> mc_json_capacity)
						{
							size_t new_capacity = context_p -> mc_json_capacity ? context_p -> mc_json_capacity : 4096;
							char *new_json_s;

							while (new_capacity < required_length)
								{
									new_capacity <<= 1;
								}

							new_json_s = (char *) realloc (context_p -> mc_json_s, new_capacity);

							if (!new_json_s)
								{
									ap_log_rerror (APLOG_MARK, APLOG_ERR, 0, req_p, "failed to allocate %lu bytes for the JSON request", (unsigned long) new_capacity);
									return HTTP_INTERNAL_SERVER_ERROR;
								}

							context_p -> mc_json_s = new_json_s;
							context_p -> mc_json_capacity = new_capacity;
						}

					memcpy (context_p -> mc_json_s + context_p -> mc_json_length, buffer_s, length);
					context_p -> mc_json_length = required_length;
				}
				break;

			case PK_FILE:
				{
					apr_status_t status;

					context_p -> mc_total_upload_size += (apr_off_t) length;

					if ((context_p -> mc_max_upload_size > 0) && (context_p -> mc_total_upload_size > context_p -> mc_max_upload_size))
						{
							ap_log_rerror (APLOG_MARK, APLOG_ERR, 0, req_p, "uploaded files are larger than the GrassrootsUploadsMaxSize of %" APR_OFF_T_FMT " bytes", context_p -> mc_max_upload_size);
							return HTTP_REQUEST_ENTITY_TOO_LARGE;
						}

					status = apr_file_write_full (context_p -> mc_current_file_p, buffer_s, length, NULL);

					if (status != APR_SUCCESS)
						{
							ap_log_rerror (APLOG_MARK, APLOG_ERR, status, req_p, "failed to write to upload file \"%s\"", context_p -> mc_current_upload_p -> uf_path_s);
							return HTTP_INTERNAL_SERVER_ERROR;
						}

					context_p -> mc_current_upload_p -> uf_size += (apr_off_t) length;
				}
				break;

			case PK_IGNORE:
			default:
				break;
		}

	return OK;
}


static int OnPartEnd (void *data_p)
{
	MultipartContext *context_p = (MultipartContext *) data_p;

	if (context_p -> mc_current_kind == PK_FILE)
		{
			UploadedFile *upload_p = context_p -> mc_current_upload_p;
			apr_status_t status = apr_file_close (context_p -> mc_current_file_p);

			context_p -> mc_current_file_p = NULL;
			context_p -> mc_current_upload_p = NULL;

			if (status != APR_SUCCESS)
				{
					ap_log_rerror (APLOG_MARK, APLOG_ERR, status, context_p -> mc_req_p, "failed to close upload file \"%s\"", upload_p -> uf_path_s);
					return HTTP_INTERNAL_SERVER_ERROR;
				}

			ap_log_rerror (APLOG_MARK, APLOG_DEBUG, 0, context_p -> mc_req_p, "saved upload \"%s\" (\"%s\", %" APR_OFF_T_FMT " bytes) to \"%s\"",
										 upload_p -> uf_part_name_s, upload_p -> uf_client_filename_s ? upload_p -> uf_client_filename_s : "", upload_p -> uf_size, upload_p -> uf_path_s);
		}

	context_p -> mc_current_kind = PK_IGNORE;

	return OK;
}


static bool CreateRequestDirectory (MultipartContext *context_p)
{
	if (!context_p -> mc_request_dir_s)
		{
			request_rec *req_p = context_p -> mc_req_p;
			char *template_s = apr_pstrcat (req_p -> pool, context_p -> mc_uploads_path_s, "/upload-XXXXXX", NULL);

			/* mkdtemp creates a uniquely-named directory that only this user can access */
			if (template_s && mkdtemp (template_s))
				{
					context_p -> mc_request_dir_s = template_s;
				}
			else
				{
					ap_log_rerror (APLOG_MARK, APLOG_ERR, APR_FROM_OS_ERROR (errno), req_p, "failed to create upload directory in \"%s\"", context_p -> mc_uploads_path_s);
					return false;
				}
		}

	return true;
}


/*
 * Get a filename that is safe to use on disk from the one that the client
 * sent. Any directory components are removed and only alphanumerics, '.',
 * '-' and '_' are kept so that the original name and extension are still
 * recognisable to services and users.
 */
static const char *GetSanitisedFilename (apr_pool_t *pool_p, const char *client_filename_s)
{
	const char *start_s = client_filename_s;
	char *sanitised_s;
	size_t i = 0;

	if (!start_s)
		{
			return "upload";
		}

	/* Strip any path, using either separator since browsers on Windows may send them */
	{
		const char *c_s;

		for (c_s = client_filename_s; *c_s != '\0'; ++ c_s)
			{
				if ((*c_s == '/') || (*c_s == '\\'))
					{
						start_s = c_s + 1;
					}
			}
	}

	/* Don't create hidden files or names such as ".." */
	while (*start_s == '.')
		{
			++ start_s;
		}

	sanitised_s = (char *) apr_palloc (pool_p, MAX_SAVED_FILENAME_LENGTH + 1);

	for ( ; (*start_s != '\0') && (i < MAX_SAVED_FILENAME_LENGTH); ++ start_s, ++ i)
		{
			const char c = *start_s;

			if (((c >= 'a') && (c <= 'z')) || ((c >= 'A') && (c <= 'Z')) || ((c >= '0') && (c <= '9')) || (c == '.') || (c == '-') || (c == '_'))
				{
					sanitised_s [i] = c;
				}
			else
				{
					sanitised_s [i] = '_';
				}
		}

	sanitised_s [i] = '\0';

	return (i > 0) ? sanitised_s : "upload";
}


static UploadedFile *FindUpload (MultipartContext *context_p, const char *part_name_s)
{
	UploadedFile *uploads_p = (UploadedFile *) context_p -> mc_uploads_p -> elts;
	int i;

	for (i = 0; i < context_p -> mc_uploads_p -> nelts; ++ i)
		{
			if (strcmp (uploads_p [i].uf_part_name_s, part_name_s) == 0)
				{
					return uploads_p + i;
				}
		}

	return NULL;
}


/*
 * Walk the whole request replacing the value of every "current_value"
 * that refers to an upload, so that it works however deeply the
 * parameters are nested within services and parameter groups.
 */
static int ReplaceUploadPlaceholders (json_t *value_p, MultipartContext *context_p)
{
	int res = OK;

	if (json_is_object (value_p))
		{
			const char *key_s;
			json_t *child_p;
			void *iter_p = json_object_iter (value_p);

			while (iter_p && (res == OK))
				{
					key_s = json_object_iter_key (iter_p);
					child_p = json_object_iter_value (iter_p);

					if (strcmp (key_s, PARAM_CURRENT_VALUE_S) == 0)
						{
							res = ReplaceCurrentValue (value_p, key_s, child_p, context_p);
						}
					else
						{
							res = ReplaceUploadPlaceholders (child_p, context_p);
						}

					iter_p = json_object_iter_next (value_p, iter_p);
				}
		}
	else if (json_is_array (value_p))
		{
			size_t i;
			json_t *child_p;

			json_array_foreach (value_p, i, child_p)
				{
					res = ReplaceUploadPlaceholders (child_p, context_p);

					if (res != OK)
						{
							break;
						}
				}
		}

	return res;
}


/*
 * A parameter's current value can be a single value or, for parameters in
 * repeatable groups, an array with a value for each entry. Each of these
 * values can be an upload placeholder.
 */
static int ReplaceCurrentValue (json_t *parent_p, const char *key_s, json_t *current_value_p, MultipartContext *context_p)
{
	int res = OK;

	if (json_is_array (current_value_p))
		{
			/* "current_value": [ "@upload:part_0", { "protocol": "file", "value": "@upload:part_1" }, ... ] */
			size_t i;
			json_t *value_p;

			json_array_foreach (current_value_p, i, value_p)
				{
					UploadedFile *upload_p = NULL;
					json_t *new_value_p = NULL;

					res = ReplaceUploadValue (value_p, context_p, &new_value_p, &upload_p);

					if ((res == OK) && new_value_p)
						{
							/* Replacing an existing element is safe whilst iterating over the array */
							if (json_array_set_new (current_value_p, i, new_value_p) == 0)
								{
									/* This is NULL for a previous upload */
									if (upload_p)
										{
											upload_p -> uf_referenced_flag = true;
										}
								}
							else
								{
									res = HTTP_INTERNAL_SERVER_ERROR;
								}
						}

					if (res != OK)
						{
							break;
						}
				}
		}
	else
		{
			UploadedFile *upload_p = NULL;
			json_t *new_value_p = NULL;

			res = ReplaceUploadValue (current_value_p, context_p, &new_value_p, &upload_p);

			if ((res == OK) && new_value_p)
				{
					/* Replacing the value of an existing key is safe while iterating over the parent */
					if (json_object_set_new (parent_p, key_s, new_value_p) == 0)
						{
							/* This is NULL for a previous upload */
							if (upload_p)
								{
									upload_p -> uf_referenced_flag = true;
								}
						}
					else
						{
							res = HTTP_INTERNAL_SERVER_ERROR;
						}
				}
		}

	return res;
}


/*
 * Replace a single value that may be an upload placeholder.
 *
 * A resource placeholder, { "protocol": "file", "value": "@upload:part" },
 * is updated in place. A string placeholder, "@upload:part", has to be
 * replaced by a new file resource, which is stored in *new_value_pp along
 * with its upload in *upload_pp, so that the caller can put it in place of
 * the string and then mark the upload as referenced.
 */
static int ReplaceUploadValue (json_t *value_p, MultipartContext *context_p, json_t **new_value_pp, UploadedFile **upload_pp)
{
	int res = OK;

	*new_value_pp = NULL;
	*upload_pp = NULL;

	if (json_is_string (value_p))
		{
			const char *previous_path_s = NULL;
			UploadedFile *upload_p = NULL;

			res = GetPathForPreviousUpload (value_p, context_p, &previous_path_s);

			if ((res == OK) && previous_path_s)
				{
					/* "@uploaded:upload-XXXXXX/0-reads.fa" */
					*new_value_pp = json_pack ("{s:s,s:s}", RESOURCE_PROTOCOL_S, PROTOCOL_FILE_S, RESOURCE_VALUE_S, previous_path_s);

					return (*new_value_pp ? OK : HTTP_INTERNAL_SERVER_ERROR);
				}
			else if (res != OK)
				{
					return res;
				}

			upload_p = GetUploadForPlaceholder (value_p, context_p, &res);

			if (upload_p)
				{
					json_t *resource_p = json_pack ("{s:s,s:s}", RESOURCE_PROTOCOL_S, PROTOCOL_FILE_S, RESOURCE_VALUE_S, upload_p -> uf_path_s);

					if (resource_p)
						{
							if (upload_p -> uf_client_filename_s)
								{
									json_object_set_new (resource_p, RESOURCE_TITLE_S, json_string (upload_p -> uf_client_filename_s));
								}

							*new_value_pp = resource_p;
							*upload_pp = upload_p;
						}
					else
						{
							res = HTTP_INTERNAL_SERVER_ERROR;
						}
				}
		}
	else if (json_is_object (value_p))
		{
			json_t *resource_value_p = json_object_get (value_p, RESOURCE_VALUE_S);
			const char *previous_path_s = NULL;
			UploadedFile *upload_p = NULL;

			res = GetPathForPreviousUpload (resource_value_p, context_p, &previous_path_s);

			if ((res == OK) && previous_path_s)
				{
					/* { "protocol": "file", "value": "@uploaded:upload-XXXXXX/0-reads.fa" } */
					if ((json_object_set_new (value_p, RESOURCE_VALUE_S, json_string (previous_path_s)) == 0) &&
							(json_object_set_new (value_p, RESOURCE_PROTOCOL_S, json_string (PROTOCOL_FILE_S)) == 0))
						{
							return OK;
						}

					return HTTP_INTERNAL_SERVER_ERROR;
				}
			else if (res != OK)
				{
					return res;
				}

			upload_p = GetUploadForPlaceholder (resource_value_p, context_p, &res);

			if (upload_p)
				{
					if ((json_object_set_new (value_p, RESOURCE_VALUE_S, json_string (upload_p -> uf_path_s)) == 0) &&
							(json_object_set_new (value_p, RESOURCE_PROTOCOL_S, json_string (PROTOCOL_FILE_S)) == 0))
						{
							if (upload_p -> uf_client_filename_s && !json_object_get (value_p, RESOURCE_TITLE_S))
								{
									json_object_set_new (value_p, RESOURCE_TITLE_S, json_string (upload_p -> uf_client_filename_s));
								}

							upload_p -> uf_referenced_flag = true;
						}
					else
						{
							res = HTTP_INTERNAL_SERVER_ERROR;
						}
				}
			else if (res == OK)
				{
					res = ReplaceUploadPlaceholders (value_p, context_p);
				}
		}
	else
		{
			res = ReplaceUploadPlaceholders (value_p, context_p);
		}

	return res;
}


/*
 * If value_p refers to a file uploaded by a previous request,
 * "@uploaded:upload-XXXXXX/0-reads.fa", get its path. The reference is
 * relative to the uploads directory and must be exactly the form that
 * GetUploadsAsJSON () sends back to clients, so that it can't refer to
 * anything outside of the uploads directory. If the file no longer exists,
 * e.g. it has been cleaned up, HTTP_PRECONDITION_FAILED is returned so that
 * the client knows to upload the file again.
 */
static int GetPathForPreviousUpload (const json_t *value_p, MultipartContext *context_p, const char **path_ss)
{
	*path_ss = NULL;

	if (json_is_string (value_p))
		{
			static const size_t s_prefix_length = sizeof (MULTIPART_PREVIOUS_UPLOAD_PREFIX_S) - 1;
			const char *value_s = json_string_value (value_p);

			if (strncmp (value_s, MULTIPART_PREVIOUS_UPLOAD_PREFIX_S, s_prefix_length) == 0)
				{
					request_rec *req_p = context_p -> mc_req_p;
					const char *reference_s = value_s + s_prefix_length;
					const char *path_s;
					apr_finfo_t info;
					apr_status_t status;

					if (!IsValidPreviousUploadReference (reference_s))
						{
							ap_log_rerror (APLOG_MARK, APLOG_ERR, 0, req_p, "invalid previous upload reference \"%s\"", reference_s);
							return HTTP_BAD_REQUEST;
						}

					path_s = apr_pstrcat (req_p -> pool, context_p -> mc_uploads_path_s, "/", reference_s, NULL);

					status = apr_stat (&info, path_s, APR_FINFO_TYPE, req_p -> pool);

					if ((status != APR_SUCCESS) || (info.filetype != APR_REG))
						{
							ap_log_rerror (APLOG_MARK, APLOG_INFO, status, req_p, "previous upload \"%s\" no longer exists", reference_s);
							return HTTP_PRECONDITION_FAILED;
						}

					/* Mark it as recently used so that it isn't cleaned up whilst it is still being used */
					status = apr_file_mtime_set (path_s, apr_time_now (), req_p -> pool);

					if (status != APR_SUCCESS)
						{
							ap_log_rerror (APLOG_MARK, APLOG_WARNING, status, req_p, "failed to update the modification time of \"%s\"", path_s);
						}

					*path_ss = path_s;
				}
		}

	return OK;
}


/*
 * A reference must be "upload-XXXXXX/<file>", where the directory is exactly
 * what mkdtemp () creates in CreateRequestDirectory () and the file only
 * uses the characters that GetSanitisedFilename () does.
 */
static bool IsValidPreviousUploadReference (const char *reference_s)
{
	static const char * const s_dir_prefix_s = "upload-";
	static const size_t s_num_random_chars = 6;
	const size_t prefix_length = strlen (s_dir_prefix_s);
	const char *separator_s = strchr (reference_s, '/');

	if (separator_s && (strncmp (reference_s, s_dir_prefix_s, prefix_length) == 0) && ((size_t) (separator_s - reference_s) == prefix_length + s_num_random_chars))
		{
			const char *filename_s = separator_s + 1;
			size_t i;

			for (i = prefix_length; i < prefix_length + s_num_random_chars; ++ i)
				{
					const char c = reference_s [i];

					if (! (((c >= 'a') && (c <= 'z')) || ((c >= 'A') && (c <= 'Z')) || ((c >= '0') && (c <= '9'))))
						{
							return false;
						}
				}

			return IsSafePathComponent (filename_s, strlen (filename_s));
		}

	return false;
}


static bool IsSafePathComponent (const char *start_s, const size_t length)
{
	size_t i;

	/* This also rules out "." and ".." */
	if ((length == 0) || (length > MAX_SAVED_FILENAME_LENGTH + 32) || (*start_s == '.'))
		{
			return false;
		}

	for (i = 0; i < length; ++ i)
		{
			const char c = start_s [i];

			if (! (((c >= 'a') && (c <= 'z')) || ((c >= 'A') && (c <= 'Z')) || ((c >= '0') && (c <= '9')) || (c == '.') || (c == '-') || (c == '_')))
				{
					return false;
				}
		}

	return true;
}


/*
 * Get the reference that clients can use to refer to an uploaded file in
 * later requests, which is its path relative to the uploads directory,
 * i.e. "upload-XXXXXX/<file>".
 */
static const char *GetUploadReference (apr_pool_t *pool_p, const char *path_s)
{
	const char *filename_s = strrchr (path_s, '/');

	if (filename_s && (filename_s > path_s))
		{
			const char *dir_s = filename_s - 1;

			while ((dir_s > path_s) && (*dir_s != '/'))
				{
					-- dir_s;
				}

			if (*dir_s == '/')
				{
					++ dir_s;
				}

			return apr_pstrdup (pool_p, dir_s);
		}

	return NULL;
}


/*
 * Get the details of the files that were uploaded and kept, so that the
 * client can refer to them in later requests rather than uploading them
 * again.
 */
static json_t *GetUploadsAsJSON (MultipartContext *context_p)
{
	json_t *uploads_json_p = json_array ();

	if (uploads_json_p)
		{
			UploadedFile *uploads_p = (UploadedFile *) context_p -> mc_uploads_p -> elts;
			int i;

			for (i = 0; i < context_p -> mc_uploads_p -> nelts; ++ i)
				{
					UploadedFile *upload_p = uploads_p + i;

					if (upload_p -> uf_referenced_flag)
						{
							const char *reference_s = GetUploadReference (context_p -> mc_req_p -> pool, upload_p -> uf_path_s);

							if (reference_s)
								{
									json_t *upload_json_p = json_pack ("{s:s,s:s,s:I}",
																										 MULTIPART_UPLOAD_PART_KEY_S, upload_p -> uf_part_name_s,
																										 MULTIPART_UPLOAD_REFERENCE_KEY_S, reference_s,
																										 MULTIPART_UPLOAD_SIZE_KEY_S, (json_int_t) upload_p -> uf_size);

									if (upload_json_p)
										{
											if (upload_p -> uf_client_filename_s)
												{
													json_object_set_new (upload_json_p, MULTIPART_UPLOAD_FILENAME_KEY_S, json_string (upload_p -> uf_client_filename_s));
												}

											json_array_append_new (uploads_json_p, upload_json_p);
										}
								}
						}
				}
		}

	return uploads_json_p;
}


/*
 * If value_p is an upload placeholder, get the upload that it refers to.
 * If it refers to a part that wasn't uploaded, *res_p is set to an error.
 */
static UploadedFile *GetUploadForPlaceholder (json_t *value_p, MultipartContext *context_p, int *res_p)
{
	if (json_is_string (value_p))
		{
			static const size_t s_prefix_length = sizeof (MULTIPART_UPLOAD_PLACEHOLDER_PREFIX_S) - 1;
			const char *value_s = json_string_value (value_p);

			if (strncmp (value_s, MULTIPART_UPLOAD_PLACEHOLDER_PREFIX_S, s_prefix_length) == 0)
				{
					const char *part_name_s = value_s + s_prefix_length;
					UploadedFile *upload_p = FindUpload (context_p, part_name_s);

					if (!upload_p)
						{
							ap_log_rerror (APLOG_MARK, APLOG_ERR, 0, context_p -> mc_req_p, "request refers to upload \"%s\" but no part with that name was sent", part_name_s);
							*res_p = HTTP_BAD_REQUEST;
						}

					return upload_p;
				}
		}

	return NULL;
}


static void RemoveUploads (MultipartContext *context_p, bool only_unreferenced_flag)
{
	UploadedFile *uploads_p = (UploadedFile *) context_p -> mc_uploads_p -> elts;
	request_rec *req_p = context_p -> mc_req_p;
	int i;

	for (i = 0; i < context_p -> mc_uploads_p -> nelts; ++ i)
		{
			UploadedFile *upload_p = uploads_p + i;

			if ((!only_unreferenced_flag) || (!upload_p -> uf_referenced_flag))
				{
					apr_status_t status = apr_file_remove (upload_p -> uf_path_s, req_p -> pool);

					if (status == APR_SUCCESS)
						{
							ap_log_rerror (APLOG_MARK, APLOG_DEBUG, 0, req_p, "removed upload \"%s\"", upload_p -> uf_path_s);
						}
					else
						{
							ap_log_rerror (APLOG_MARK, APLOG_WARNING, status, req_p, "failed to remove upload \"%s\"", upload_p -> uf_path_s);
						}
				}
		}

	if (context_p -> mc_request_dir_s)
		{
			/* This only succeeds if no referenced uploads are left in it */
			apr_dir_remove (context_p -> mc_request_dir_s, req_p -> pool);
		}
}
