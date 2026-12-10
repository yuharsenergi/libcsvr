/********************************************************************************
 * @file libcsvr.c
 * @author Ergi (yuharsenergi@gmail.com)
 * @brief Collection functions of all the csvr main runtime functions
 * @version 0.1
 * @date 2022-11-27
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
#include <stdint.h>
#include <string.h>
#include <pthread.h>
#include <netinet/tcp.h>
#include <sys/uio.h>
#include <sys/stat.h>
#include <signal.h>

#ifdef _WIN32
#include <windows.h>
#include <winsock2.h>
#include <ws2tcpip.h>
#else
#include <poll.h>
#include <unistd.h>
#endif

#include "libcsvr.h"
#include "libcsvr_response.h"
#include "libcsvr_signal.h"

#ifndef PACKAGE_NAME
#define PACKAGE_NAME CSVR_NAME
#endif

#ifndef PACKAGE_VERSION
#define PACKAGE_VERSION CSVR_VERSION
#endif

/* don't care about the case. set all to lower cases */
#define HEADER_CONTENT_LENGTH_KEY "content-length: "
#define HEADER_CONTENT_TYPE_KEY   "content-type: "
#define DEFAULT_MESSAGE_ALLOCATION 3
#define DEFAULT_SERVER_NAME       CSVR_NAME"-"CSVR_VERSION

#define MINIMUM_REQUEST_TYPE_LENGTH CSVR_STRLEN("PUT")
#define MAXIMUM_REQUEST_TYPE_LENGTH CSVR_STRLEN("DELETE")

#define CSVR_READ_CHUNK_SIZE 8192
#define CSVR_MAX_HEADER_SIZE (64 * 1024)        // DoS Protection : max header 64 KB
#define CSVR_MAX_BODY_SIZE   (16 * 1024 * 1024) // DoS Protection : max body 16 MB

#define CSVR_DEFAULT_THREAD_POOL_SIZE 2
#define CSVR_QUEUE_CAPACITY   4096

static long _totalConnectionNow = 0;
static int _totalConnectionAllowed = 100;
static pthread_t _serverThreads;
static pthread_mutex_t _lockRead = PTHREAD_MUTEX_INITIALIZER;
static pthread_mutex_t _lockCount = PTHREAD_MUTEX_INITIALIZER;
static pthread_mutex_t _lockSearchPath = PTHREAD_MUTEX_INITIALIZER;

CSVR_STATIC csvrErrCode_e getHeaderKeyValue(const char *header, const char *key, char *dest, size_t maxlen);

/***************************************************************************************************************
 * @brief Structure to save all the allocated pointer information during 
 *        csvrAsyncronousThreads and csvrProcessUserProcedureThreads. The pointer
 *        must be freed in the threads callback function.
 ***************************************************************************************************************/
typedef struct
{
    csvrServer_t *server;
    csvrRequest_t *request;
}csvrThreadsData_t;

typedef struct {
    csvrServer_t *server;
    int clientfd;
    char clientAddress[INET_ADDRSTRLEN];
} csvrJob_t;

typedef struct {
    csvrJob_t jobs[CSVR_QUEUE_CAPACITY];
    int head;
    int tail;
    int count;
    bool shutdown;
    pthread_mutex_t lock;
    pthread_cond_t notEmpty;
    pthread_t *workers;
    int numWorkers;
} csvrThreadPool_t;

static csvrThreadPool_t _pool;

/***************************************************************************************************************
 * @brief: For logging purpose
 ***************************************************************************************************************/
static char *_typeStringTranslator[] = 
{
    [csvrTypeNotKnown ] = "",
    [csvrTypeGet      ] = "GET ",
    [csvrTypePut      ] = "PUT ",
    [csvrTypePost     ] = "POST",
    [csvrTypeHead     ] = "HEAD",
    [csvrTypeDelete   ] = "DELETE",
    [csvrTypeUnknwon  ] = "",
};


CSVR_STATIC int csvrGetCpuCoreCount(void)
{
    long cores = CSVR_DEFAULT_THREAD_POOL_SIZE;

#ifdef _WIN32
    SYSTEM_INFO sysinfo;
    GetSystemInfo(&sysinfo);
    cores = (long)sysinfo.dwNumberOfProcessors;
#elif defined(_SC_NPROCESSORS_ONLN)
    cores = sysconf(_SC_NPROCESSORS_ONLN);
#endif

    if(cores < 1)
    {
        cores = CSVR_DEFAULT_THREAD_POOL_SIZE;
    }
    return (int)cores;
}

CSVR_STATIC void csvrIncreaseConnectionCounter()
{
    pthread_mutex_lock(&_lockCount);
    _totalConnectionNow++;
    pthread_mutex_unlock(&_lockCount);
}

CSVR_STATIC void csvrDecreaseConnectionCounter()
{
    pthread_mutex_lock(&_lockCount);
    _totalConnectionNow--;
    pthread_mutex_unlock(&_lockCount);
}

csvrRequestType_e getRequestType(const char* header)
{
    csvrRequestType_e type = csvrTypeUnknwon;
    if(!memcmp("POST", header, 4))
    {
        type = csvrTypePost;
    }
    else if(!memcmp("GET", header, 3))
    {
        type = csvrTypeGet;
    }
    else if(!memcmp("HEAD", header, 4))
    {
        type = csvrTypeHead;
    }
    else if(!memcmp("DELETE", header, 6))
    {
        type = csvrTypeDelete;
    }
    else if(!memcmp("PUT", header, 3))
    {
        type = csvrTypePut;
    }
    return type;
}

int csvrGetContentLength(const char *header, size_t headerLen)
{
    (void)headerLen;
    char buf[32];
    if(getHeaderKeyValue(header, "Content-Length", buf, sizeof(buf)) == csvrSuccess)
    {
        long val = strtol(buf, NULL, 10);
        if(val > 0 && val <= INT32_MAX)
        {
            return (int)val;
        }
    }
    return 0;
}

size_t csvrGetHeaderFromPayload(char **output, const char* payload, size_t payloadLen)
{
    if(output == NULL || payload == NULL || payloadLen == 0)
    {
        return 0;
    }

    char *header = NULL;
    size_t headerLength = 0;

    for (size_t index = 0; index < payloadLen; index++)
    {
        /* Get 0x0D 0x0A 0x0D 0x0A */
        if(!memcmp(payload+index, CSVR_BODY_SEPARATOR, CSVR_STRLEN(CSVR_BODY_SEPARATOR)))
        {
            headerLength = index + CSVR_STRLEN(CSVR_BODY_SEPARATOR);
            header = calloc((headerLength + 1), sizeof(char));
            if(header)
            {
                memset(header, 0, (headerLength + 1));
                memcpy(header, payload, headerLength);
            }
            break;
        }
    }
    *output = header;
    return headerLength;
}

CSVR_STATIC const char *contentTypeTranslator(csvrContentType_e contentType)
{
    switch(contentType){
        case applicationJson: return "application/json";
        case applicationJs:   return "application/javascript";
        case textHtml:        return "text/html";
        case textPlain:       return "text/plain";
        default: break;
    }
    return "text/plain";
}

/**
 * @brief function helper to get content type
 * 
 * @param[in] header 
 * 
 * @return One of the `csvrContentType_e` enum
 */
csvrContentType_e csvrGetContentType(const char *header)
{
    char buf[128];
    memset(buf, 0, sizeof(buf));
    if(getHeaderKeyValue(header, "Content-Type", buf, sizeof(buf)) != csvrSuccess)
    {
        return noContentType;
    }

    if(strncasecmp(buf, "application/json", 16) == 0)
        return applicationJson;
    if(strncasecmp(buf, "application/javascript", 22) == 0)
        return applicationJs;
    if(strncasecmp(buf, "text/html", 9) == 0)
        return textHtml;
    if(strncasecmp(buf, "text/plain", 10) == 0)
        return textPlain;

    return noContentType;
}

CSVR_STATIC csvrErrCode_e getHeaderKeyValue(const char *header, const char *key, char *dest, size_t maxlen)
{
    if(header == NULL || key == NULL || dest == NULL || maxlen == 0)
    {
        return csvrInvalidInput;
    }

    size_t keyLen = CSVR_STRLEN(key);
    const char *line = header;

    while(*line)
    {
        const char *eol = strstr(line, CSVR_HEADER_SEPARATOR);
        size_t lineLen = eol ? (size_t)(eol - line) : strlen(line);

        if(lineLen > keyLen + 1 &&
           strncasecmp(line, key, keyLen) == 0 &&
           line[keyLen] == ':')
        {
            const char *val = line + keyLen + 1;
            size_t valLen = lineLen - (keyLen + 1);

            /* Skip leading whitespace */
            while(valLen > 0 && (*val == ' ' || *val == '\t'))
            {
                val++;
                valLen--;
            }

            size_t copyLen = (valLen < maxlen - 1) ? valLen : (maxlen - 1);
            memcpy(dest, val, copyLen);
            dest[copyLen] = '\0';
            return csvrSuccess;
        }

        if(!eol) break;
        line = eol + 2; // skip "\r\n"
    }

    dest[0] = '\0';
    return csvrNotAnError;
}

CSVR_STATIC csvrErrCode_e getRequestUriPath(const char *header, char *dest, size_t maxlen)
{
    if(header == NULL || dest == NULL || maxlen == 0)
    {
        return csvrInvalidInput;
    }

    const char *firstSpace = strchr(header, ' ');
    if(firstSpace == NULL) return csvrInvalidHeader;

    const char *uriStart = firstSpace + 1;
    const char *secondSpace = strstr(uriStart, " HTTP");
    const char *eol = strstr(header, CSVR_HEADER_SEPARATOR);

    if(secondSpace == NULL || (eol != NULL && secondSpace > eol))
    {
        return csvrInvalidHeader;
    }

    size_t uriLen = (size_t)(secondSpace - uriStart);
    size_t copyLen = (uriLen < maxlen - 1) ? uriLen : (maxlen - 1);
    memcpy(dest, uriStart, copyLen);
    dest[copyLen] = '\0';
    return csvrSuccess;
}

CSVR_STATIC csvrHttpVersion_e getHttpVersion(const char *header)
{
    if(header == NULL) return http1_0;
    const char *ptr = strstr(header, "HTTP/");
    if(ptr != NULL && strncmp(ptr + 5, "1.1", 3) == 0)
    {
        return http1_1;
    }
    return http1_0;
}

/***************************************************************************************************************
 * @brief Functions to read all the data from the client socket.
 * 
 * @param[in, out] output 
 * @return This function return following value : 
 *          csvrInvalidInput,
 *          csvrCannotListenSocket,
 *          csvrCannotAcceptSocket,
 *          csvrSuccess
 ***************************************************************************************************************/
CSVR_STATIC csvrErrCode_e csvrClientReader(csvrRequest_t *output)
{
    if(output == NULL)
    {
        return csvrInvalidInput;
    }

    output->header = NULL;
    output->content = NULL;
    output->message = NULL;
    output->contentLength = 0;

    size_t cap = CSVR_READ_CHUNK_SIZE;
    size_t lenMessage = 0;
    char *message = malloc(cap);
    if(message == NULL)
    {
        return csvrSystemFailure;
    }

    struct pollfd pfd;
    pfd.fd = output->clientfd;
    pfd.events = POLLIN;

    char *headerEnd = NULL;
    size_t headerLen = 0;
    size_t totalExpected = 0;
    bool headerParsed = false;

    while(1)
    {
        int pret = poll(&pfd, 1, 10000); // (ms), Timeout 10 second
        if(pret <= 0)
        {
            CSVR_FREE(message);
            return csvrFailedReadSocket;
        }

        if(lenMessage + CSVR_READ_CHUNK_SIZE + 1 > cap)
        {
            if(cap >= CSVR_MAX_HEADER_SIZE + CSVR_MAX_BODY_SIZE)
            {
                CSVR_FREE(message);
                return csvrSystemFailure;
            }
            size_t newCap = cap * 2;
            char *tmp = realloc(message, newCap);
            if(tmp == NULL)
            {
                CSVR_FREE(message);
                return csvrSystemFailure;
            }
            message = tmp;
            cap = newCap;
        }

        ssize_t n = recv(output->clientfd, message + lenMessage, cap - lenMessage - 1, 0);
        if(n <= 0)
        {
            CSVR_FREE(message);
            return csvrFailedReadSocket;
        }

        lenMessage += (size_t)n;
        message[lenMessage] = '\0';

        if(!headerParsed)
        {
            headerEnd = strstr(message, CSVR_BODY_SEPARATOR);
            if(headerEnd != NULL)
            {
                headerParsed = true;
                headerLen = (size_t)(headerEnd - message) + 4; // include "\r\n\r\n"

                output->header = malloc(headerLen + 1);
                if(!output->header)
                {
                    CSVR_FREE(message);
                    return csvrSystemFailure;
                }
                memcpy(output->header, message, headerLen);
                output->header[headerLen] = '\0';

                if(output->type == csvrTypeNotKnown)
                {
                    output->type = getRequestType(output->header);
                }
                output->httpVersion = getHttpVersion(output->header);
                getHeaderKeyValue(output->header, "Host", output->host, sizeof(output->host));
                if(getRequestUriPath(output->header, output->path, sizeof(output->path)) != csvrSuccess)
                {
                    CSVR_FREE(message);
                    CSVR_FREE(output->header);
                    return csvrInvalidHeader;
                }

                if(output->type == csvrTypePost || output->type == csvrTypePut)
                {
                    output->contentType = csvrGetContentType(output->header);
                    output->contentLength = csvrGetContentLength(output->header, headerLen);
                    if(output->contentLength <= 0)
                    {
                        CSVR_FREE(message);
                        return csvrNoContentLength;
                    }
                    if((size_t)output->contentLength > CSVR_MAX_BODY_SIZE)
                    {
                        CSVR_FREE(message);
                        return csvrSystemFailure;
                    }
                    totalExpected = headerLen + (size_t)output->contentLength;
                }
                else
                {
                    totalExpected = headerLen;
                }
            }
            else if(lenMessage > CSVR_MAX_HEADER_SIZE)
            {
                CSVR_FREE(message);
                return csvrInvalidHeader;
            }
        }

        if(headerParsed && lenMessage >= totalExpected)
        {
            break;
        }
    }

    if(output->contentLength > 0)
    {
        output->content = malloc((size_t)output->contentLength + 1);
        if(!output->content)
        {
            CSVR_FREE(message);
            CSVR_FREE(output->header);
            return csvrSystemFailure;
        }
        memcpy(output->content, message + headerLen, (size_t)output->contentLength);
        output->content[output->contentLength] = '\0';
    }

    output->message = message;
    return csvrSuccess;
}

/************************************************************************************************************
 * @brief Function to search for registered URI in the csvrPathUrl_t object.
 * 
 * @param[in] input Pointer to the csvrPathUrl_t linked list.
 * @param[in] path The requested URI path.
 * @param[in] type The request type defined in csvrRequestType_e enumeration.
 * @return This function will return NULL if no URI of requested path not registered. Otherwise, it will return
 *         current pointer of the path linked list.
 *************************************************************************************************************/
CSVR_STATIC struct csvrPathUrl_t *csvrSearchUri(struct csvrPathUrl_t *input, const char *path, csvrRequestType_e type)
{
    if (input == NULL || CSVR_STRLEN(path) == 0) {
        return NULL;
    }

    struct csvrPathUrl_t* current = input;
    while(current != NULL) {
        if ((current->type == type) && (CSVR_STRLEN(current->name) > 0) && (strcmp(current->name, path) == 0)) {
            break;
        }
        current = current->next;
    }

    return current;
}

CSVR_STATIC void csvrHandleClientJob(csvrJob_t *job)
{
    if (job == NULL) {
        return;
    }

    csvrRequest_t request;
    memset(&request, 0, sizeof(request));
    request.clientfd = job->clientfd;
    memcpy(request.clientAddress, job->clientAddress, sizeof(request.clientAddress));
    memcpy(request.serverName, job->server->serverName, sizeof(request.serverName) - 1);

    csvrIncreaseConnectionCounter();

    csvrErrCode_e readStatus = csvrClientReader(&request);
    if(readStatus == csvrSuccess)
    {
        pthread_mutex_lock(&_lockSearchPath);
        struct csvrPathUrl_t *path = csvrSearchUri(job->server->path, request.path, request.type);
        pthread_mutex_unlock(&_lockSearchPath);

        if(path)
        {
            (*path->callbackFunction)(&request, path->userData);
        }
        else
        {
            csvrSendResponseError(&request, csvrResponseNotFound, "Not Found");
            csvrReadFinish(&request, NULL);
        }
    }
    else if(readStatus == csvrNoContentLength)
    {
        csvrSendResponseError(&request, csvrResponseLengthRequired, "Length Required");
        csvrReadFinish(&request, NULL);
    }
    else if(readStatus == csvrFailedReadSocket)
    {
        csvrReadFinish(&request, NULL);
    }
    else
    {
        csvrSendResponseError(&request, csvrResponseInternalServerError, "Internal Server Error");
        csvrReadFinish(&request, NULL);
    }

    csvrDecreaseConnectionCounter();
}

CSVR_STATIC void *csvrWorkerThread(void *arg)
{
    (void)arg;
    while(1)
    {
        pthread_mutex_lock(&_pool.lock);
        while(_pool.count == 0 && !_pool.shutdown)
        {
            pthread_cond_wait(&_pool.notEmpty, &_pool.lock);
        }
        if(_pool.shutdown && _pool.count == 0)
        {
            pthread_mutex_unlock(&_pool.lock);
            break;
        }
        csvrJob_t job = _pool.jobs[_pool.head];
        _pool.head = (_pool.head + 1) % CSVR_QUEUE_CAPACITY;
        _pool.count--;
        pthread_mutex_unlock(&_pool.lock);

        csvrHandleClientJob(&job);
    }
    return NULL;
}

CSVR_STATIC int8_t csvrInitPoolWorker(csvrServer_t *server) {
    if (server == NULL) {
        return -2;
    }

    /* Init Thread Pool based on the core CPU */
    memset(&_pool, 0, sizeof(_pool));
    pthread_mutex_init(&_pool.lock, NULL);
    pthread_cond_init(&_pool.notEmpty, NULL);

    _pool.numWorkers = csvrGetCpuCoreCount();
    _pool.workers = calloc((size_t)_pool.numWorkers, sizeof(pthread_t));
    if(_pool.workers == NULL)
    {
        pthread_mutex_destroy(&_pool.lock);
        pthread_cond_destroy(&_pool.notEmpty);
        server->asyncFlag = false;
        return -1;
    }

    int spawned = 0;
    for(int i = 0; i < _pool.numWorkers; i++)
    {
        if(pthread_create(&_pool.workers[i], NULL, csvrWorkerThread, NULL) == 0)
        {
            spawned++;
        }
    }
    _pool.numWorkers = spawned; // only join the successful spawned worker

    if(_pool.numWorkers == 0)
    {
        CSVR_FREE(_pool.workers);
        pthread_mutex_destroy(&_pool.lock);
        pthread_cond_destroy(&_pool.notEmpty);
        server->asyncFlag = false;
        return -1;
    }
    return 0;
}

CSVR_STATIC void csvrShutdownPoolWorker() {
    pthread_mutex_lock(&_pool.lock);
    _pool.shutdown = true;
    pthread_cond_broadcast(&_pool.notEmpty);
    pthread_mutex_unlock(&_pool.lock);

    for(int i = 0; i < _pool.numWorkers; i++)
    {
        pthread_join(_pool.workers[i], NULL);
    }
    CSVR_FREE(_pool.workers);

    pthread_mutex_destroy(&_pool.lock);
    pthread_cond_destroy(&_pool.notEmpty);
}

CSVR_STATIC void *csvrAsyncronousThreads(void *arg)
{
    csvrThreadsData_t *threadsData = (csvrThreadsData_t *)arg;
    if(threadsData == NULL || threadsData->server == NULL) pthread_exit(NULL);

    csvrServer_t *server = threadsData->server;
    CSVR_FREE(threadsData);
    server->asyncFlag = true;

    if (csvrInitPoolWorker(server) != 0) {
        pthread_exit(NULL);
    }

    printf("[INFO] Server is listening at port %u\n", server->port);

    while(server->asyncFlag)
    {
        struct sockaddr_in client;
        socklen_t peerAddrSize = sizeof(client);
        int clientfd = accept(server->sockfd, (struct sockaddr *)&client, &peerAddrSize);
        if(clientfd < 0)
        {
            if(errno == EINTR) continue;
            break; // Socket was closed by csvrShutdown
        }

        /* enabled TCP_NODELAY for low latency */
        int flag = 1;
        setsockopt(clientfd, IPPROTO_TCP, TCP_NODELAY, &flag, sizeof(flag));

        pthread_mutex_lock(&_pool.lock);
        if(_pool.count < CSVR_QUEUE_CAPACITY)
        {
            csvrJob_t *job = &_pool.jobs[_pool.tail];
            job->server = server;
            job->clientfd = clientfd;
            inet_ntop(AF_INET, &client.sin_addr, job->clientAddress, INET_ADDRSTRLEN);

            _pool.tail = (_pool.tail + 1) % CSVR_QUEUE_CAPACITY;
            _pool.count++;
            pthread_cond_signal(&_pool.notEmpty);
            pthread_mutex_unlock(&_pool.lock);
        }
        else
        {
            /* Queue full: reject the request */
            pthread_mutex_unlock(&_pool.lock);
            close(clientfd);
        }
    }

    /* Graceful shutdown worker threads */
    csvrShutdownPoolWorker();

    pthread_exit(NULL);
}

csvrServer_t *csvrInit(uint16_t port)
{
    csvrServer_t * server = NULL;
    server = calloc(1, sizeof(csvrServer_t));
    if(server == NULL)
    {
        printf("[ERROR] Cannot allocate server object memory\n");
        return NULL;
    }

    memset(server, 0, sizeof(csvrServer_t));
    server->port  = port;
    server->sockfd = -1;
    server->sockfd = socket(AF_INET, SOCK_STREAM, 0);
    if (server->sockfd == -1)
    {
        printf("[ERROR] Cannot create socket: ");CSVR_PRINT_ERRNO();
        CSVR_FREE(server);
        return NULL;
    }

    int enable = 1;
    if(setsockopt(server->sockfd, SOL_SOCKET, SO_REUSEADDR, &enable, sizeof(enable)) == -1)
    {
        printf("[ERROR] Cannot setsockopt socket: ");CSVR_PRINT_ERRNO();
        close(server->sockfd);
        server->sockfd = -1;
        CSVR_FREE(server);
        return NULL;
    }

    /**<  Assign IP, dan PORT to be used for server *///
    struct sockaddr_in servaddr;
    memset(&servaddr, 0, sizeof(servaddr)); 
    servaddr.sin_family      = AF_INET;
    servaddr.sin_addr.s_addr = htonl(INADDR_ANY);
    servaddr.sin_port        = htons(server->port);

    /**<  Binding newly created socket to given IP and verification *///
    int tryTimes = 0;
    while (bind(server->sockfd, (struct sockaddr*)&servaddr, sizeof(servaddr)) != 0)
    {
        if(tryTimes > 10)
        {
            printf("[ERROR] Cannot create socket: ");CSVR_PRINT_ERRNO();
            close(server->sockfd);
            CSVR_FREE(server);
            return NULL;
        }
        printf("[DEBUG] Try %d binding socket failed: ", tryTimes);CSVR_PRINT_ERRNO();
        tryTimes++;
        /* Delay 1 second */
        USLEEP(1000000);
    }

    /**<  Listen to the newly bind socket *///
    if (listen(server->sockfd, _totalConnectionAllowed) != 0)
    {
        printf("[ERROR] Failed listen socket: %s\n", strerror(errno));
        close(server->sockfd);
        CSVR_FREE(server);
        return NULL;
    }

    memset(server->serverName, 0, sizeof(server->serverName));
    snprintf(server->serverName, sizeof(server->serverName), "%s-%s", CSVR_NAME, CSVR_VERSION);

    server->path = NULL;
    return server;
}

csvrErrCode_e csvrSetMaxRequestAllowed(int maxConnection)
{
    if(maxConnection > 100)
    {
        _totalConnectionAllowed = maxConnection;
    }
    return csvrSuccess;
}

csvrErrCode_e csvrSetCustomServerName(csvrServer_t *server, const char *serverName, ...) // NOSONAR
{
    if(server == NULL || serverName == NULL)
    {
        return csvrInvalidInput;
    }

    char *temp = NULL;
    va_list aptr;
    va_start(aptr, serverName);
    int ret = vasprintf(&temp, serverName, aptr); // NOSONAR
    va_end(aptr);
    if(ret == -1)
    {
        return csvrSystemFailure;
    }

    if(CSVR_STRLEN(temp) == 0)
    {
        CSVR_FREE(temp);
        return csvrNotAnError;
    }

    memset(server->serverName, 0, sizeof(server->serverName));
    snprintf(server->serverName, sizeof(server->serverName), "%s", temp);
    CSVR_FREE(temp);
    return csvrSuccess;
}

csvrErrCode_e csvrServerStart(csvrServer_t *server)
{
    if(server == NULL)
    {
        return csvrInvalidInput;
    }

    if(server->asyncFlag == true) return csvrNotAnError;

    csvrThreadsData_t *threadsData = NULL;
    threadsData = calloc(1, sizeof(csvrThreadsData_t));
    memset(threadsData, 0, sizeof(csvrThreadsData_t));
    threadsData->server = server;

    int status = pthread_create(&_serverThreads,NULL,csvrAsyncronousThreads,(void*)threadsData); // NO SONAR
    if(status != 0)
    {
        CSVR_FREE(threadsData);
        return csvrSystemFailure;
    }

    /* If server initialization procedure above success, init the signal */
    csvrSignalInit();

    return csvrSuccess;
}

CSVR_STATIC char *csvrSetUserCustomHeader(const csvrResponse_t *response)
{
    if (response == NULL) {
        return NULL;
    }

    char *result = NULL;
    int retprint;
    for (size_t index = 0; index < response->header.total; index++)
    {
        if(index == 0)
        {
            retprint = asprintf(&result,"%s",response->header.data[index]);
            if(retprint == -1)
            {
                return NULL;
            }
        }
        else
        {
            char * temp = NULL;
            retprint = asprintf(&temp,"%s%s",result, response->header.data[index]);
            CSVR_FREE(result);
            if(retprint == -1)
            {
                return NULL;
            }

            /* Allocate the new appended header */
            retprint = asprintf(&result,"%s",temp);
            CSVR_FREE(temp);
            if(retprint == -1)
            {
                return NULL;
            }
        }
    }
    return result;
}

CSVR_STATIC ssize_t csvrWriteAll(int fd, struct iovec *iov, int iovcnt)
{
    ssize_t totalWritten = 0;
    while(iovcnt > 0)
    {
        ssize_t n = writev(fd, iov, iovcnt);
        if(n < 0)
        {
            if(errno == EINTR) continue;
            return -1;
        }
        totalWritten += n;
        while(iovcnt > 0 && (size_t)n >= iov->iov_len)
        {
            n -= (ssize_t)iov->iov_len;
            iov++;
            iovcnt--;
        }
        if(iovcnt > 0 && n > 0)
        {
            iov->iov_base = (char *)iov->iov_base + n;
            iov->iov_len -= (size_t)n;
        }
    }
    return totalWritten;
}

csvrErrCode_e csvrSendResponse(csvrRequest_t *request, csvrResponse_t *response)
{
    if(request == NULL || response == NULL)
    {
        return csvrInvalidInput;
    }
    if(response->body == NULL)
    {
        return csvrInvalidBody;
    }

    char dtime[64];
    memset(dtime,0,sizeof(dtime));
    time_t now = time(NULL);
    struct tm tm;
    #ifdef _WIN32
    gmtime_s(&tm, &now);
    #else
    gmtime_r(&now, &tm);
    #endif
    strftime(dtime, sizeof(dtime), "%a, %d %b %Y %H:%M:%S GMT", &tm);

    size_t bodyLen = (response->contentLength > 0) ? response->contentLength : strlen(response->body);
    char *additionalHeader = csvrSetUserCustomHeader(response);

    char *headerBuf = NULL;
    int headerLen = asprintf(&headerBuf,
        "HTTP/1.1 200 OK\r\n"
        "Server: %s\r\n"
        "Accept-Ranges: none\r\n"
        "Vary: Accept-Encoding\r\n"
        "Last-Modified: %s\r\n"
        "Connection: close\r\n"
        "Content-Type: %s\r\n"
        "Content-Length: %zu\r\n"
        "%s"
        "\r\n",
        request->serverName,
        dtime,
        (response->contentType) ? contentTypeTranslator(response->contentType) : "text/plain",
        bodyLen,
        additionalHeader ? additionalHeader : "");
    CSVR_FREE(additionalHeader);

    if(headerLen == -1 || headerBuf == NULL)
    {
        return csvrSystemFailure;
    }

    /* Send header + body in 1 syscall without copying */
    struct iovec iov[2];
    iov[0].iov_base = headerBuf;
    iov[0].iov_len  = (size_t)headerLen;
    iov[1].iov_base = response->body;
    iov[1].iov_len  = bodyLen;

    ssize_t sent = csvrWriteAll(request->clientfd, iov, (bodyLen > 0) ? 2 : 1);
    CSVR_FREE(headerBuf);

    return (sent >= 0) ? csvrSuccess : csvrFailedSendData;
}

csvrErrCode_e csvrSendResponseError(csvrRequest_t * request, csvrHttpResponseCode_e code, const char* desc)
{
    if(request == NULL || desc == NULL)
    {
        return csvrInvalidInput;
    }

    csvrErrCode_e ret = csvrSuccess;
    char dtime[64];
    memset(dtime,0,sizeof(dtime));
    time_t now = time(0);
    struct tm tm;
    #ifdef _WIN32
    gmtime_s(&tm, &now);
    #else
    gmtime_r(&now, &tm);
    #endif
    strftime(dtime, sizeof(dtime), "%a, %d %b %Y %H:%M:%S %Z", &tm);

    char *message = NULL;
    char *payload = NULL;
    char *header  = NULL;
    int retprint  = -1;
    if(csvrResponseGenerateHTMLContent(&message, request, code) == csvrSuccess)
    {
        retprint = asprintf(&header,
            "Content-Type: text/html; charset=utf-8\r\n"
            "Content-Length: %lu\r\n",
            CSVR_STRLEN(message));
        if(retprint == -1)
        {
            /* Send empty reply */
            printf("[%s %s] %s Empty reply - Failed allocate memory\n",_typeStringTranslator[request->type], request->clientAddress, request->path);
            send(request->clientfd, "", 0, MSG_NOSIGNAL);
            CSVR_FREE(payload);
            CSVR_FREE(message);
            return csvrSuccess;
        }
    }
    
    retprint = asprintf(&payload, 
        "HTTP/1.1 %d %s\r\n"
        "Server: %s\r\n"
        "Accept-Ranges: none\r\n"
        "Vary: Accept-Encoding\r\n"
        "Last-Modified: %s\r\n"
        "Connection: close\r\n"
        "%s"
        "\r\n"
        "%s", 
        code, desc,
        request->serverName,
        dtime,
        header ? header : "",
        message ? message : ""
        );

    ssize_t sendStatus = 0;
    if(retprint == -1)
    {
        /* Send empty reply */
        printf("[%s %s] %s Empty reply - Failed allocate memory\n",_typeStringTranslator[request->type], request->clientAddress, request->path);
        send(request->clientfd, "", 0, MSG_NOSIGNAL);
    }
    else
    {
        printf("[%s %s] %s %i %s\n",_typeStringTranslator[request->type], request->clientAddress, request->path, code, desc);
        sendStatus = send(request->clientfd, payload, CSVR_STRLEN(payload), MSG_NOSIGNAL);
    }

    if(sendStatus > 0)
    {
        ret = csvrSuccess;
    }
    else
    {
        ret = csvrFailedSendData;
    }

    CSVR_FREE(header);
    CSVR_FREE(payload);
    CSVR_FREE(message);
    return ret;
}

csvrErrCode_e csvrRead(const csvrServer_t *server, csvrRequest_t *output)
{
    if(server == NULL || output == NULL)
    {
        return csvrInvalidInput;
    }

    csvrErrCode_e ret = csvrSystemFailure;
    pthread_mutex_lock(&_lockRead);
    do
    {
        struct sockaddr_in client;  
        memset(&client,0,sizeof(struct sockaddr_in));

        /* 2. Get the socket configuration to get the client address */
        socklen_t peerAddrSize = sizeof(client);
        output->clientfd = -1;
        output->clientfd = accept(server->sockfd, (struct sockaddr*)&client, &peerAddrSize);
        if (output->clientfd < 0)
        {
            ret = csvrCannotAcceptSocket;
            break;
        }

        struct in_addr ipAddr = client.sin_addr;
        memset(output->clientAddress,0,sizeof(output->clientAddress));
        inet_ntop(AF_INET, &ipAddr, output->clientAddress, INET_ADDRSTRLEN );

        ret = csvrClientReader(output);
        if(ret != csvrSuccess)
        {
            continue;
        }
    }while(0);
    pthread_mutex_unlock(&_lockRead);
    return ret;
}

csvrErrCode_e csvrReadFinish(csvrRequest_t *request, csvrResponse_t *response)
{
    if(request)
    {
        int sockType = 0;
        int ret = 0;
        socklen_t optlen = sizeof(sockType);
        ret = getsockopt(request->clientfd,SOL_SOCKET,SO_TYPE, &sockType, &optlen);
        /* Shutdown the read and write connections */
        if(ret == 0)
        {
            ret = shutdown(request->clientfd, SHUT_RDWR);
            /* catch the errno */
            if(ret == 0)
            {
                close(request->clientfd);
                request->clientfd = -1;
            }
        }
        CSVR_FREE(request->message);
        CSVR_FREE(request->header);
        CSVR_FREE(request->content);
    }

    if(response == NULL)
    {
        return csvrSuccess;
    }

    /* Free header if any */
    if (response->header.data)
    {
        for(size_t i = 0; i < response->header.total;i++)
        {
            CSVR_FREE(response->header.data[i]);
        }
        CSVR_FREE(response->header.data);
    }

    /* Free body */
    CSVR_FREE(response->body);

    return csvrSuccess;
}

csvrErrCode_e csvrShutdown(csvrServer_t *server)
{
    if(server == NULL)
    {
        return csvrInvalidInput;
    }

    printf("[INFO] Shutdown server\n");
    if(server->asyncFlag)
    {
        printf("[INFO] Canceling threads\n");
        #if 1
        server->asyncFlag = false;
        shutdown(server->sockfd, SHUT_RDWR);
        close(server->sockfd);
        #else
        pthread_cancel(_serverThreads);
        #endif
        pthread_join(_serverThreads, NULL);
    }

    printf("[INFO] Closing running socket\n");
    int sockType = 0;
    int ret = 0;
    socklen_t optlen = sizeof(sockType);
    ret = getsockopt(server->sockfd,SOL_SOCKET,SO_TYPE,&sockType, &optlen);
    /* Shutdown the read and write connections */
    if(ret == 0)
    {
        ret = shutdown(server->sockfd, SHUT_RDWR);
        /* catch the errno */
        if(ret == 0)
        {
            ret = close(server->sockfd);
            if(ret < 0)
            {
                printf("[INFO] Closing server socket failed: (%d) %s",errno, strerror(errno));
            }
            else
            {
                printf("[INFO] Server closed properly\n");
            }
        }
    }

    if(server->path)
    {
        struct csvrPathUrl_t* current = server->path;
        struct csvrPathUrl_t* next = NULL;
        while (current)
        {
            next = current->next;
            printf("[INFO] Cleaning URI %s\n",current->name);
            CSVR_FREE(current->name);
            CSVR_FREE(current);
            current = next;
        }

        printf("[INFO] Cleaning URI finished\n");
    }

    CSVR_FREE(server);
    printf("[INFO] Shutdown procedure finished\n");

    csvrSignalDestroy();

    return csvrSuccess;
}

csvrErrCode_e csvrJoin(void)
{
    if(!csvrSignalWait())
    {
        return csvrSuccess;
    }
    return csvrNotAnError;
}

long csvrGetTotalConnection()
{
    pthread_mutex_lock(&_lockCount);
    long total = _totalConnectionNow;
    pthread_mutex_unlock(&_lockCount);
    return total;
}

static void csvrRevertAddCustomHeader(char*** input, size_t len) {
    if (input == NULL) {
        return;
    }

    char **current = *input;
    for (size_t idx = 0; idx < len; idx++) {
        CSVR_FREE(current[idx]);
    }
    CSVR_FREE(current);
    *input = NULL;
}

csvrErrCode_e csvrAddCustomHeader(csvrResponse_t*input, const char *key, const char*value)
{
    if(input == NULL || key == NULL || value == NULL)
    {
        return csvrInvalidInput;
    }

    char *buffer = NULL;
    int retprint = asprintf(&buffer,"%s: %s%s",key,value,CSVR_HEADER_SEPARATOR);
    if(retprint == -1)
    {
        return csvrSystemFailure;
    }

    char **newHeader = NULL;
    newHeader = calloc(input->header.total + 1, sizeof(char*));
    if(newHeader == NULL)
    {
        CSVR_FREE(buffer);
        return csvrSystemFailure;
    }
    input->header.total++;

    for(size_t i = 0; i < (input->header.total - 1);i++)
    {
        retprint = asprintf(&(newHeader[i]), "%s", input->header.data[i]);
        if(retprint == -1)
        {
            CSVR_FREE(buffer);
            csvrRevertAddCustomHeader(&newHeader, input->header.total);
            return csvrSystemFailure;
        }
        CSVR_FREE(input->header.data[i]);
    }
    retprint = asprintf(&(newHeader[input->header.total - 1]), "%s", buffer);
    if(retprint == -1)
    {
        CSVR_FREE(buffer);
        csvrRevertAddCustomHeader(&newHeader, input->header.total);
        return csvrSystemFailure;
    }
    CSVR_FREE(buffer);

    CSVR_FREE(input->header.data);
    input->header.data = newHeader;
    return csvrSuccess;
}

csvrErrCode_e csvrAddPath(csvrServer_t *server, const char *path, csvrRequestType_e type, void *(*callbackFunction)(csvrRequest_t *, void *), void*userData)
{
    if(server == NULL || path == NULL || (*callbackFunction) == NULL)
    {
        return csvrInvalidInput;
    }

    /* Handle if server not initialize yet */
    if(server->sockfd == -1)
    {
        return csvrNotAnError;
    }

    /* Search if URI already exists */
    struct csvrPathUrl_t * current = NULL;
    if(server->path)
    {
        current = server->path;
        while(current)
        {
            /* Check if the path and the type is exists */
            if(current->name && !strcmp(current->name, path) && current->type == type)
            {
                return csvrUriAlreadyExists;
            }
            current = current->next;
        }
    }

    /* Initialize new memory to saved the new path */
    struct csvrPathUrl_t * newPath = NULL;
    newPath = (struct csvrPathUrl_t*)calloc(1, sizeof(struct csvrPathUrl_t));
    if(newPath == NULL)
    {
        return csvrSystemFailure;
    }

    newPath->type = type;
    newPath->name = strdup(path);
    newPath->callbackFunction = (*callbackFunction);
    newPath->userData = userData;
    newPath->next = server->path;
    server->path = newPath;

    printf("[DEBUG] Initializing path '%s' with '%s' type success\n", newPath->name, _typeStringTranslator[newPath->type]);
    return csvrSuccess;
}

csvrErrCode_e csvrAddContent(csvrResponse_t *input, csvrContentType_e contentType, const char *content, ...) // NOSONAR
{
    if(input == NULL || content == NULL)
    {
        return csvrInvalidInput;
    }

    char *bodyTemp = NULL;
    va_list aptr;
    va_start(aptr, content);
    int ret = vasprintf(&bodyTemp, content, aptr); // NOSONAR
    va_end(aptr);
    if(ret == -1)
    {
        return csvrSystemFailure;
    }

    CSVR_FREE(input->body);
    ret = asprintf(&(input->body), "%s", bodyTemp);
    if(ret == -1)
    {
        CSVR_FREE(bodyTemp);
        return csvrSystemFailure;
    }

    /* Set the content-type enumeration here */
    input->contentType = contentType;

    CSVR_FREE(bodyTemp);
    return csvrSuccess;
}

csvrErrCode_e csvrAddContentFromFile(csvrResponse_t *input, csvrContentType_e contentType, const char *arg, ...)
{
    if(input == NULL || arg == NULL) return csvrInvalidInput;

    char *path = NULL;
    va_list aptr;
    va_start(aptr, arg);
    int ret = vasprintf(&path, arg, aptr);
    va_end(aptr);
    if(ret == -1) return csvrSystemFailure;

    FILE *fp = fopen(path, "rb");
    CSVR_FREE(path);
    if(fp == NULL) return csvrSystemFailure;

    struct stat st;
    if(fstat(fileno(fp), &st) != 0 || st.st_size < 0)
    {
        fclose(fp);
        return csvrSystemFailure;
    }

    size_t fileSize = (size_t)st.st_size;
    char *temp = malloc(fileSize + 1);
    if(temp == NULL)
    {
        fclose(fp);
        return csvrSystemFailure;
    }

    size_t nread = fread(temp, 1, fileSize, fp);
    fclose(fp);
    temp[nread] = '\0';

    CSVR_FREE(input->body);
    input->body = temp;
    input->contentLength = nread;
    input->contentType = contentType;
    return csvrSuccess;
}
