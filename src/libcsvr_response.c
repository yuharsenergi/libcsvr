/********************************************************************************
 * @file libcsvr_response.c
 * @ingroup libcsvr_response
 * @author Ergi (yuharsenergi@gmail.com)
 * @brief Collection functions of creating response payload for csvr
 * @version 0.1
 * @date 2022-12-06
 * 
 * @copyright Copyright (c) 2022 Yuharsen Ergi
 * Permission is hereby granted, free of charge, to any person obtaining a copy
 * of this software and associated documentation files (the "Software"), to deal
 * in the Software without restriction, including without limitation the rights
 * to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
 * copies of the Software, and to permit persons to whom the Software is
 * furnished to do so, subject to the following conditions:
 * 
 * The above copyright notice and this permission notice shall be included in all
 * copies or substantial portions of the Software.
 * 
 * THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
 * IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
 * FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
 * AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
 * LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
 * OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE
 * SOFTWARE.
 * 
********************************************************************************/
#include <ctype.h>
#include <errno.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>
#include <stdint.h>
#include <string.h>
#include <pthread.h>

#include "libcsvr_response.h"

static char *csvrEscapeHtml(const char *src)
{
    if(src == NULL)
    {
        return NULL;
    }

    /* count the output length */
    size_t outLen = 0;
    for(const char *p = src; *p != '\0'; p++)
    {
        switch(*p)
        {
            case '&':  outLen += 5; break; // &amp;
            case '<':  outLen += 4; break; // &lt;
            case '>':  outLen += 4; break; // &gt;
            case '"':  outLen += 6; break; // &quot;
            case '\'': outLen += 5; break; // &#39;
            default:   outLen += 1; break;
        }
    }

    char *dst = calloc(outLen + 1, sizeof(char));
    if(dst == NULL)
    {
        return NULL;
    }

    /* copy and escape */
    char *q = dst;
    for(const char *p = src; *p != '\0'; p++)
    {
        switch(*p)
        {
            case '&':  memcpy(q, "&amp;",  5); q += 5; break;
            case '<':  memcpy(q, "&lt;",   4); q += 4; break;
            case '>':  memcpy(q, "&gt;",   4); q += 4; break;
            case '"':  memcpy(q, "&quot;", 6); q += 6; break;
            case '\'': memcpy(q, "&#39;",  5); q += 5; break;
            default:   *q++ = *p;              break;
        }
    }
    *q = '\0';
    return dst;
}

csvrErrCode_e csvrResponseGenerateHTMLContent(char **dest, const csvrRequest_t * request, csvrHttpResponseCode_e code)
{
    if(dest == NULL)
    {
        return csvrInvalidInput;
    }

    int retprint = -1;
    static const char *typeStr[] = 
    {
        [csvrTypeNotKnown ] = "",
        [csvrTypeGet      ] = "GET ",
        [csvrTypePut      ] = "PUT ",
        [csvrTypePost     ] = "POST ",
        [csvrTypeHead     ] = "HEAD ",
        [csvrTypeDelete   ] = "DELETE ",
        [csvrTypeUnknwon  ] = "",
    };

    const char *method = (request->type >= 0 && request->type < csvrTypeMax) ? typeStr[request->type] : "";

    switch (code)
    {
        case csvrResponseNotFound: {
            char *escapedPath = csvrEscapeHtml(request->path);
            if(escapedPath == NULL)
            {
                return csvrSystemFailure;
            }
            retprint = asprintf(dest,
                "<!DOCTYPE html>\n"
                "<html lang=\"en\">\n"
                "\t<head>\n"
                "\t\t<meta charset=\"utf-8\">\n"
                "\t\t<title>Error</title>\n"
                "\t</head>\n"
                "\t<body>\n"
                "\t\t<pre>Cannot %s %s</pre>\n"
                "\t</body>\n"
                "</html>\n",
                method,
                escapedPath
            );
            CSVR_FREE(escapedPath);
            break;
        }
        case csvrResponseInternalServerError: {
            retprint = asprintf(dest,
                "<!DOCTYPE html>\n"
                "<html lang=\"en\">\n"
                "\t<head>\n"
                "\t\t<meta charset=\"utf-8\">\n"
                "\t\t<title>Error</title>\n"
                "\t</head>\n"
                "\t<body>\n"
                "\t\t<pre>Internal Server Error</pre>\n"
                "\t</body>\n"
                "</html>\n"
            );
            break;
        }
        default: {
            retprint = 0;
            break;
        }
    }

    if(retprint == -1)
    {
        *dest = NULL;
        return csvrSystemFailure;
    }
    else if(retprint == 0)
    {
        *dest = NULL;
        return csvrNotAnError;
    }
    return csvrSuccess;
}
