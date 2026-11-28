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
 * @brief Support for Grassroots requests sent as multipart/form-data so
 * that files can be uploaded alongside the JSON request.
 *
 * The request body must contain a part named
 * MULTIPART_JSON_PART_NAME_S that holds the usual Grassroots JSON request.
 * Every other named part is treated as an uploaded file and is streamed to
 * a new, uniquely-named directory under the configured uploads path.
 *
 * A parameter in the JSON request refers to an uploaded file by setting its
 * current value to the placeholder MULTIPART_UPLOAD_PLACEHOLDER_PREFIX_S
 * followed by the name of the part, either as a plain string
 *
 *   "current_value": "@upload:reads"
 *
 * or as the "value" of a resource
 *
 *   "current_value": { "protocol": "file", "value": "@upload:reads" }
 *
 * For parameters in repeatable groups, whose current value is an array with
 * a value for each entry, any of the array's elements can be a placeholder
 * in either of these forms
 *
 *   "current_value": [ "@upload:reads_1", { "protocol": "file", "value": "@upload:reads_2" } ]
 *
 * Each placeholder is replaced by a file resource pointing at the saved file
 * before the request is processed. The details of the saved files are added
 * to the response under MULTIPART_UPLOADS_RESPONSE_KEY_S, e.g.
 *
 *   "uploads": [ { "part": "reads", "reference": "upload-AbC123/0-reads.fa", "size": 1234, "filename": "reads.fa" } ]
 *
 * so that a later request can use the same file without uploading it again,
 * by using MULTIPART_PREVIOUS_UPLOAD_PREFIX_S followed by the reference
 *
 *   "current_value": "@uploaded:upload-AbC123/0-reads.fa"
 *
 * or the resource form of this. If the file no longer exists, the request
 * fails with HTTP_PRECONDITION_FAILED so that the client can upload it again. Uploaded files that are not referenced
 * by any placeholder are deleted straight away. Referenced files are left in
 * place, since asynchronous jobs may still need them after the request has
 * finished, so the uploads directory needs to be cleaned up periodically.
 */

#ifndef MULTIPART_REQUEST_H_
#define MULTIPART_REQUEST_H_

#include <stdbool.h>

#include "httpd.h"
#include "jansson.h"


/** The name of the part that holds the Grassroots JSON request. */
#define MULTIPART_JSON_PART_NAME_S "grassroots_request"

/** The prefix for a parameter value that refers to an uploaded file. */
#define MULTIPART_UPLOAD_PLACEHOLDER_PREFIX_S "@upload:"

/**
 * The prefix for a parameter value that refers to a file uploaded by a
 * previous request, followed by the reference that the server sent back for it.
 */
#define MULTIPART_PREVIOUS_UPLOAD_PREFIX_S "@uploaded:"

/** The key in the response for the details of the files that were uploaded. */
#define MULTIPART_UPLOADS_RESPONSE_KEY_S "uploads"

/** The keys for each uploaded file's details in the response. */
#define MULTIPART_UPLOAD_PART_KEY_S "part"
#define MULTIPART_UPLOAD_REFERENCE_KEY_S "reference"
#define MULTIPART_UPLOAD_SIZE_KEY_S "size"
#define MULTIPART_UPLOAD_FILENAME_KEY_S "filename"


#ifdef __cplusplus
extern "C"
{
#endif


/**
 * Check whether a request has a multipart/form-data body.
 *
 * @param req_p The request to check.
 * @return <code>true</code> if the request's Content-Type is
 * multipart/form-data, <code>false</code> otherwise.
 *
 * @ingroup httpd_server
 */
bool IsMultipartRequest (request_rec *req_p);


/**
 * Read a multipart/form-data request, saving any uploaded files and
 * returning the JSON request with the upload placeholders replaced by
 * the paths of the saved files.
 *
 * @param req_p The request to read.
 * @param uploads_path_s The directory to save uploaded files under. If this
 * is <code>NULL</code> then file uploads are disabled and
 * HTTP_UNSUPPORTED_MEDIA_TYPE is returned.
 * @param max_upload_size The maximum total size in bytes of all of the
 * uploaded files in the request. Any value less than or equal to zero means
 * that there is no limit other than Apache's LimitRequestBody.
 * @param json_pp Where the JSON request will be stored upon success. The
 * caller is responsible for calling json_decref () on it.
 * @param uploads_pp If this is not <code>NULL</code>, where the details of
 * the uploaded files to add to the response will be stored upon success.
 * The caller is responsible for calling json_decref () on it.
 * @return OK upon success or the HTTP status code to return to the client
 * upon error.
 *
 * @ingroup httpd_server
 */
int GetMultipartRequestAsJSON (request_rec *req_p, const char *uploads_path_s, apr_off_t max_upload_size, json_t **json_pp, json_t **uploads_pp);


#ifdef __cplusplus
}
#endif


#endif /* MULTIPART_REQUEST_H_ */
