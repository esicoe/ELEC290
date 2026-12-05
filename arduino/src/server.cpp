#include "web_server.h"

#include <Arduino.h>
#include <WiFiNINA.h>
#include <utility/server_drv.h>

#include "fso_link.h"
#include "message_store.h"
#include "node_config.h"
#include "web_assets.h"
#include "wifi_hotspot.h"

namespace
{

	const uint16_t PORT = 80;
	const uint8_t MAX_CONNECTIONS = 4;
	const uint8_t LINE_SIZE = 96;
	const uint8_t SCRATCH_SIZE = 128;
	const uint8_t RX_CHUNK = 64;
	const uint8_t TX_CHUNK = 128;

	// A response larger than the WiFi module's send buffer would block loop().
	const uint16_t TCP_SEND_BUFFER = 5744;
	const uint16_t HEADER_SIZE = 256;
	const uint16_t MAX_BODY = 5488; // MAX_FILE in web/scripts/embed.mjs
	static_assert(HEADER_SIZE + MAX_BODY <= TCP_SEND_BUFFER, "response could block");

	const uint32_t ACCEPT_INTERVAL_MS = 5;
	const uint32_t LISTEN_RETRY_MS = 1000;
	const uint32_t REQUEST_TIMEOUT_MS = 5000;
	const uint32_t LINGER_MS = 100;

	const uint8_t STATE_LISTENING = 1;

	const char CONTENT_LENGTH[] = "content-length:"; // lower case
	const uint8_t CONTENT_LENGTH_SIZE = sizeof(CONTENT_LENGTH) - 1;
	const uint8_t NO_MATCH = 0xFF;
	const uint16_t MAX_REQUEST_BODY = SCRATCH_SIZE - 1;

	struct Request
	{
		const char *path;	 // "/status"
		const char *query; // text after '?', or ""
		const char *body;	 // POST body, not NUL-terminated; it lives in scratch
		uint16_t bodyLength;
	};

	struct Response
	{
		const char *status;
		const char *contentType;
		const char *cacheControl;
		const char *extraHeaders; // complete lines, each ending in \r\n
		const char *body;					// must stay valid after the handler returns
		uint16_t length;
		char *scratch; // SCRATCH_SIZE bytes, safe to use as the body

		// Streamed body, for responses larger than scratch: called again each
		// time the previous piece has been sent, it writes the next piece into
		// scratch and returns its length, or 0 when done. No Content-Length is
		// sent; the body ends when the connection closes.
		uint16_t (*fill)(Response &);
		uint16_t cursor; // state for fill
		uint16_t last;
		uint8_t step;
		uint8_t offset;
		bool first;
	};

	const char JSON[] = "application/json";
	const char TEXT[] = "text/plain";

	template <size_t N>
	void sendPage(Response &response, const char *contentType,
								const char (&page)[N])
	{
		static_assert(N - 1 <= MAX_BODY, "page is too large, see MAX_BODY");
		response.contentType = contentType;
		response.body = page;
		response.length = N - 1;
	}

	template <size_t N>
	void sendError(Response &response, const char *status, const char (&text)[N])
	{
		response.status = status;
		sendPage(response, TEXT, text);
	}

	void sendAsset(Response &response, const Asset &asset)
	{
		response.contentType = asset.contentType;
		response.cacheControl = asset.immutable ? "max-age=31536000, immutable" : "no-cache";
		response.extraHeaders = "Content-Encoding: gzip\r\n";
		response.body = reinterpret_cast<const char *>(asset.data);
		response.length = asset.length;
	}

	void handleStatus(const Request &, Response &response)
	{
		response.contentType = JSON;
		response.body = response.scratch;
		response.length = snprintf(
				response.scratch, SCRATCH_SIZE,
				"{\"name\":\"%s\",\"peer\":\"%s\",\"link\":%s,\"baud\":%lu,"
				"\"max_baud\":%lu,\"rx_bad\":%u,\"uptime_ms\":%lu}",
				NODE_NAME, Link::peerName(), Link::isUp() ? "true" : "false",
				Link::baud(), Link::maxBaud(), Link::rxBad(), millis());
	}

	const char *stateName(Messages::State state)
	{
		switch (state)
		{
		case Messages::State::Queued:
			return "queued";
		case Messages::State::Sent:
			return "sent";
		case Messages::State::Delivered:
			return "delivered";
		case Messages::State::Failed:
			return "failed";
		default:
			return "received";
		}
	}

	enum : uint8_t
	{
		LIST_OPEN,
		LIST_HEAD,
		LIST_TEXT,
		LIST_TAIL,
		LIST_CLOSE,
		LIST_DONE
	};

	// [{"id":5,"from":"Node02","mine":false,"state":"received","age_ms":1234,"text":"..."},...]
	uint16_t fillMessages(Response &r)
	{
		char *out = r.scratch;
		const uint16_t cap = SCRATCH_SIZE - 1;
		uint16_t n = 0;
		for (;;)
		{
			switch (r.step)
			{
			case LIST_OPEN:
				out[n++] = '[';
				r.step = LIST_HEAD;
				break;

			case LIST_HEAD:
			{
				if (r.cursor > r.last)
				{
					r.step = LIST_CLOSE;
					break;
				}
				const Messages::Entry *e = Messages::find(r.cursor);
				if (e == nullptr)
				{
					r.cursor++; // dropped since the request arrived
					break;
				}
				const int length = snprintf(
						out + n, cap + 1 - n,
						"%s{\"id\":%u,\"from\":\"%s\",\"mine\":%s,\"state\":\"%s\","
						"\"age_ms\":%lu,\"text\":\"",
						r.first ? "" : ",", e->id, e->from,
						e->state == Messages::State::Received ? "false" : "true",
						stateName(e->state), millis() - e->stampMs);
				if (length < 0 || length > cap - n)
				{
					return n; // next piece
				}
				n += length;
				r.first = false;
				r.offset = 0;
				r.step = LIST_TEXT;
				break;
			}

			case LIST_TEXT:
			{
				const Messages::Entry *e = Messages::find(r.cursor);
				while (e != nullptr && e->text[r.offset] != '\0')
				{
					if (n + 2 > cap)
					{
						return n;
					}
					const char ch = e->text[r.offset++];
					if (ch == '"' || ch == '\\')
					{
						out[n++] = '\\';
					}
					out[n++] = ch;
				}
				r.step = LIST_TAIL;
				break;
			}

			case LIST_TAIL:
				if (n + 2 > cap)
				{
					return n;
				}
				out[n++] = '"';
				out[n++] = '}';
				r.cursor++;
				r.step = LIST_HEAD;
				break;

			case LIST_CLOSE:
				if (n + 1 > cap)
				{
					return n;
				}
				out[n++] = ']';
				r.step = LIST_DONE;
				break;

			default:
				return n;
			}
		}
	}

	void handleMessages(const Request &, Response &response)
	{
		response.contentType = JSON;
		response.fill = fillMessages;
		response.cursor = Messages::oldestId();
		response.last = Messages::newestId();
		response.step = LIST_OPEN;
		response.first = true;
	}

	// POST /send, body = the message as text/plain.
	void handleSend(const Request &request, Response &response)
	{
		if (!Messages::isValidText(request.body, request.bodyLength))
		{
			sendError(response, "400 Bad Request",
								"Messages must be 1-120 plain ASCII characters\n");
			return;
		}
		if (!Link::isUp())
		{
			sendError(response, "503 Service Unavailable", "No IR link\n");
			return;
		}
		const uint16_t id = Link::send(request.body, request.bodyLength);
		if (id == 0)
		{
			sendError(response, "503 Service Unavailable", "Send queue full, try again\n");
			return;
		}
		response.status = "202 Accepted";
		response.contentType = JSON;
		response.body = response.scratch; // the request body is no longer needed
		response.length = snprintf(response.scratch, SCRATCH_SIZE, "{\"id\":%u}", id);
	}

	struct Route
	{
		const char *method;
		const char *path;
		void (*handler)(const Request &, Response &);
	};

	// Add new URLs here. The UI's own files come from web_assets.h.
	const Route ROUTES[] = {
			{"GET", "/status", handleStatus},
			{"GET", "/messages", handleMessages},
			{"POST", "/send", handleSend},
	};

	enum class State : uint8_t
	{
		Free,
		Reading,
		SendingHeader,
		SendingBody,
		Linger
	};

	struct Connection
	{
		State state;
		uint8_t sock;
		uint32_t since;

		// Request parsing
		char line[LINE_SIZE];
		uint8_t lineLength;
		bool lineDone;
		bool lineTooLong;
		bool headerEmpty; // no characters seen yet on the current header line
		uint8_t headerMatch; // characters of "content-length:" matched so far
		bool headersDone;
		uint16_t contentLength;
		uint16_t bodyLength; // the body is read into scratch

		// Response
		Response response;
		uint16_t sent;
		char scratch[SCRATCH_SIZE];
	};

	Connection connections[MAX_CONNECTIONS];
	uint8_t nextConnection = 0;
	uint8_t serverSock = SOCK_NOT_AVAIL;
	bool listening = false;
	uint32_t lastListenAttempt = 0;
	uint32_t lastAccept = 0;

	void enter(Connection &c, State state)
	{
		c.state = state;
		c.since = millis();
	}

	void close(Connection &c)
	{
		ServerDrv::stopClient(c.sock);
		c.state = State::Free;
	}

	void closeAll()
	{
		for (Connection &c : connections)
		{
			if (c.state != State::Free)
			{
				close(c);
			}
		}
	}

	void listen()
	{
		const uint32_t now = millis();
		if (lastListenAttempt != 0 && now - lastListenAttempt < LISTEN_RETRY_MS)
		{
			return;
		}
		lastListenAttempt = now;

		if (serverSock != SOCK_NOT_AVAIL &&
				ServerDrv::getServerState(serverSock) == STATE_LISTENING)
		{
			listening = true;
			return;
		}

		serverSock = ServerDrv::getSocket();
		if (serverSock == SOCK_NOT_AVAIL)
		{
			return;
		}
		ServerDrv::startServer(PORT, serverSock);
		listening = ServerDrv::getServerState(serverSock) == STATE_LISTENING;
		if (!listening)
		{
			ServerDrv::stopClient(serverSock); // releases the socket number
			serverSock = SOCK_NOT_AVAIL;
		}
	}

	void acceptConnection()
	{
		const uint32_t now = millis();
		if (now - lastAccept < ACCEPT_INTERVAL_MS)
		{
			return;
		}
		lastAccept = now;

		Connection *slot = nullptr;
		for (Connection &c : connections)
		{
			if (c.state == State::Free)
			{
				slot = &c;
				break;
			}
		}
		if (slot == nullptr)
		{
			return; // new connections wait in the module until a slot frees up
		}

		uint8_t sock = ServerDrv::availServer(serverSock, true);
		if (sock == SOCK_NOT_AVAIL)
		{
			sock = ServerDrv::availServer(serverSock, false);
		}
		if (sock >= WIFI_MAX_SOCK_NUM || sock == serverSock)
		{
			return;
		}
		for (const Connection &c : connections)
		{
			if (c.state != State::Free && c.sock == sock)
			{
				return;
			}
		}

		slot->sock = sock;
		slot->lineLength = 0;
		slot->lineDone = false;
		slot->lineTooLong = false;
		slot->headerEmpty = true;
		slot->headerMatch = NO_MATCH;
		slot->headersDone = false;
		slot->contentLength = 0;
		slot->bodyLength = 0;
		slot->sent = 0;
		enter(*slot, State::Reading);
	}

	uint8_t receive(const Connection &c, char (&buffer)[RX_CHUNK])
	{
		uint16_t length = RX_CHUNK;
		if (!ServerDrv::getDataBuf(c.sock, reinterpret_cast<uint8_t *>(buffer),
															 &length))
		{
			return 0;
		}
		return length <= RX_CHUNK ? length : 0;
	}

	// Watches each header line for "Content-Length: <n>", in any case.
	void matchHeader(Connection &c, char ch)
	{
		if (c.headerMatch < CONTENT_LENGTH_SIZE)
		{
			const char lower = (ch >= 'A' && ch <= 'Z') ? ch + ('a' - 'A') : ch;
			c.headerMatch = lower == CONTENT_LENGTH[c.headerMatch] ? c.headerMatch + 1 : NO_MATCH;
		}
		else if (c.headerMatch == CONTENT_LENGTH_SIZE && ch >= '0' && ch <= '9')
		{
			const uint16_t value = c.contentLength * 10 + (ch - '0');
			c.contentLength = value > 9999 ? 9999 : value;
		}
	}

	bool parse(Connection &c, char ch)
	{
		if (ch == '\r')
		{
			return false;
		}
		if (ch == '\n')
		{
			if (!c.lineDone)
			{
				c.lineDone = c.lineLength > 0; // ignore blank lines before the request
				return false;
			}
			const bool endOfHeaders = c.headerEmpty;
			c.headerEmpty = true;
			return endOfHeaders;
		}
		if (c.lineDone)
		{
			if (c.headerEmpty)
			{
				c.headerMatch = 0; // first character of a header line
			}
			c.headerEmpty = false;
			matchHeader(c, ch);
		}
		else if (c.lineLength < LINE_SIZE - 1)
		{
			c.line[c.lineLength++] = ch;
		}
		else
		{
			c.lineTooLong = true;
		}
		return false;
	}

	void route(Connection &c)
	{
		Response &response = c.response;
		response.status = "200 OK";
		response.contentType = TEXT;
		response.cacheControl = "no-store";
		response.extraHeaders = "";
		response.body = "";
		response.length = 0;
		response.scratch = c.scratch;
		response.fill = nullptr;

		if (c.lineTooLong)
		{
			sendError(response, "414 URI Too Long", "URI too long\n");
			return;
		}
		if (c.contentLength > MAX_REQUEST_BODY)
		{
			sendError(response, "413 Payload Too Large", "Body too large\n");
			return;
		}

		// "METHOD /path?query HTTP/1.1"
		c.line[c.lineLength] = '\0';
		char *path = strchr(c.line, ' ');
		char *end = path ? strchr(path + 1, ' ') : nullptr;
		if (end == nullptr || path[1] != '/')
		{
			sendError(response, "400 Bad Request", "Bad request\n");
			return;
		}
		*path++ = '\0';
		*end = '\0';
		const char *method = c.line;

		Request request = {path, "", c.scratch, c.bodyLength};
		char *query = strchr(path, '?');
		if (query != nullptr)
		{
			*query = '\0';
			request.query = query + 1;
		}

		const char *allowed = nullptr; // the method this path does accept
		for (const Route &candidate : ROUTES)
		{
			if (strcmp(path, candidate.path) != 0)
			{
				continue;
			}
			if (strcmp(method, candidate.method) != 0)
			{
				allowed = candidate.method;
				continue;
			}
			candidate.handler(request, response);
			const bool generated = response.body == response.scratch;
			if (response.length > (generated ? SCRATCH_SIZE - 1 : MAX_BODY))
			{
				sendError(response, "500 Internal Server Error",
									"Response too large\n");
			}
			return;
		}
		for (const Asset &asset : ASSETS)
		{
			if (strcmp(path, asset.path) == 0)
			{
				if (strcmp(method, "GET") == 0)
				{
					sendAsset(response, asset);
					return;
				}
				allowed = "GET";
				break;
			}
		}
		if (allowed != nullptr)
		{
			sendError(response, "405 Method Not Allowed", "Method not allowed\n");
			response.extraHeaders =
					strcmp(allowed, "POST") == 0 ? "Allow: POST\r\n" : "Allow: GET\r\n";
			return;
		}
		sendError(response, "404 Not Found", "Not found\n");
	}

	void finishRequest(Connection &c)
	{
		route(c);
		enter(c, State::SendingHeader);
	}

	void stepReading(Connection &c)
	{
		char buffer[RX_CHUNK] = {};
		const uint8_t length = receive(c, buffer);
		for (uint8_t i = 0; i < length; i++)
		{
			if (!c.headersDone)
			{
				if (parse(c, buffer[i]))
				{
					c.headersDone = true;
					if (c.contentLength == 0 || c.contentLength > MAX_REQUEST_BODY)
					{
						finishRequest(c); // nothing to read, or a 413
						return;
					}
				}
				continue;
			}
			c.scratch[c.bodyLength++] = buffer[i];
			if (c.bodyLength == c.contentLength)
			{
				finishRequest(c);
				return;
			}
		}
		if (millis() - c.since >= REQUEST_TIMEOUT_MS)
		{
			close(c);
		}
	}

	void stepSendingHeader(Connection &c)
	{
		char contentLength[28] = ""; // a streamed body ends when the connection closes
		if (c.response.fill == nullptr)
		{
			snprintf(contentLength, sizeof(contentLength), "Content-Length: %u\r\n",
							 c.response.length);
		}
		char header[HEADER_SIZE];
		const int length = snprintf(header, sizeof(header),
																"HTTP/1.1 %s\r\n"
																"Content-Type: %s\r\n"
																"%s"
																"Cache-Control: %s\r\n"
																"%s"
																"Connection: close\r\n\r\n",
																c.response.status, c.response.contentType,
																contentLength, c.response.cacheControl,
																c.response.extraHeaders);
		if (length < 0 || length >= static_cast<int>(sizeof(header)) ||
				ServerDrv::sendData(c.sock, reinterpret_cast<uint8_t *>(header),
														length) != static_cast<uint16_t>(length))
		{
			close(c);
			return;
		}
		const bool hasBody = c.response.length > 0 || c.response.fill != nullptr;
		enter(c, hasBody ? State::SendingBody : State::Linger);
	}

	void stepSendingBody(Connection &c)
	{
		Response &r = c.response;
		if (r.fill != nullptr && c.sent == r.length) // previous piece fully sent
		{
			r.length = r.fill(r);
			r.body = r.scratch;
			c.sent = 0;
			if (r.length == 0)
			{
				enter(c, State::Linger);
				return;
			}
		}
		const uint16_t remaining = c.response.length - c.sent;
		const uint16_t chunk = remaining < TX_CHUNK ? remaining : TX_CHUNK;
		const uint16_t written = ServerDrv::sendData(
				c.sock, reinterpret_cast<const uint8_t *>(c.response.body) + c.sent,
				chunk);
		if (written == 0 || written > chunk)
		{
			close(c); // the client has gone
			return;
		}
		c.sent += written;
		if (c.sent == c.response.length && r.fill == nullptr)
		{
			enter(c, State::Linger);
		}
	}

	void stepLinger(Connection &c)
	{
		char buffer[RX_CHUNK];
		receive(c, buffer);
		if (millis() - c.since >= LINGER_MS)
		{
			close(c);
		}
	}

	void step(Connection &c)
	{
		switch (c.state)
		{
		case State::Free:
			break;
		case State::Reading:
			stepReading(c);
			break;
		case State::SendingHeader:
			stepSendingHeader(c);
			break;
		case State::SendingBody:
			stepSendingBody(c);
			break;
		case State::Linger:
			stepLinger(c);
			break;
		}
	}

} // namespace

namespace WebServer
{

	void begin()
	{
		for (Connection &c : connections)
		{
			c.state = State::Free;
		}
		serverSock = SOCK_NOT_AVAIL;
		listening = false;
		lastListenAttempt = 0;
	}

	void update()
	{
		if (!Hotspot::isUp())
		{
			if (listening)
			{
				closeAll();
				listening = false;
			}
			return;
		}
		if (!listening)
		{
			listen();
			return;
		}

		acceptConnection();
		step(connections[nextConnection]);
		nextConnection = (nextConnection + 1) % MAX_CONNECTIONS;
	}

} // namespace WebServer
