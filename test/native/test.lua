-- Cases for the shared C++ layer, driven through the `test` glue of test_main.cpp

local passed = 0

local function case(name, fn)
	fn()
	passed = passed + 1
	print(string.format("ok  %s", name))
end

local function eq(expected, actual, message)
	if expected ~= actual then
		error(string.format("%s: expected <%s>, got <%s>", message, tostring(expected), tostring(actual)), 2)
	end
end

-- Fake engine http.request: records the call and returns two values
local forwarded = {}
http = {
	request = function(...)
		table.insert(forwarded, { n = select("#", ...), ... })
		return "fwd1", "fwd2"
	end,
}

local responses = {}

local function collect(tag)
	return function(self, id, response)
		table.insert(responses, { tag = tag, self = self, id = id, response = response })
	end
end

local function take_responses()
	local list = responses
	responses = {}
	return list
end

test.initialize(true, { ["network.http_timeout"] = "7", ["http2.log"] = "1" })

case("module registered with the platform backend", function()
	eq("test", http2.backend, "backend")
	eq("function", type(http2.request), "request")
end)

case("native request: arguments reach the platform", function()
	http2.request("https://example.com/a?token=secret", "POST", collect("a"),
		{ ["Content-Type"] = "application/json", ["X-Number"] = 5, [1] = "skipped", ["X-Bool"] = true },
		"a\0b\255", { timeout = 2.5 })

	local requests = test.requests()
	eq(1, #requests, "requests")
	local r = requests[1]
	eq("https://example.com/a?token=secret", r.url, "url")
	eq("POST", r.method, "method")
	eq("a\0b\255", r.body, "binary body")
	eq(2500, r.timeout_ms, "timeout")
	eq("application/json", r.headers["Content-Type"], "content-type")
	eq("5", r.headers["X-Number"], "number header")
	eq(nil, r.headers["X-Bool"], "boolean header skipped")
	eq(0, #forwarded, "not forwarded")

	local logs = test.logs()
	assert(logs:find("Ignoring non%-string data"), "warning for skipped headers")
end)

case("default timeout is network.http_timeout", function()
	http2.request("https://example.com/", "GET", collect("t"))
	eq(7000, test.requests()[1].timeout_ms, "timeout")
end)

case("success response: fields like http.request plus protocol and sent", function()
	http2.request("https://example.com/b", "GET", collect("b"))
	local id = test.requests()[1].id

	test.deliver(id, {
		status = 206,
		body = "x\0y",
		headers = { { "content-type", "text/plain" }, { "content-range", "bytes 10-12/100" } },
		url = "https://example.com/final",
		protocol = "h2",
		sent = true,
	}, true)

	eq(0, #take_responses(), "nothing before update")
	test.update()

	local list = take_responses()
	eq(1, #list, "responses")
	local response = list[1].response
	eq("self", list[1].self.name, "self")
	eq("number", type(list[1].id), "id is the message hash")
	eq(206, response.status, "status")
	eq("x\0y", response.response, "body with NUL")
	eq("text/plain", response.headers["content-type"], "header")
	eq("https://example.com/final", response.url, "url")
	eq(10, response.range_start, "range_start")
	eq(12, response.range_end, "range_end")
	eq(100, response.document_size, "document_size")
	eq(nil, response.error, "no error")
	eq(nil, response.error_kind, "no error kind")
	eq(true, response.sent, "sent")
	eq("h2", response.protocol, "protocol")
	eq(nil, response.path, "no path")
end)

case("without Content-Range the document is the whole body", function()
	http2.request("https://example.com/c", "GET", collect("c"))
	test.deliver(test.requests()[1].id, { status = 200, body = "12345", sent = true })
	test.update()
	local response = take_responses()[1].response
	eq(0, response.range_start, "range_start")
	eq(4, response.range_end, "range_end")
	eq(5, response.document_size, "document_size")
end)

case("failure response: status 0, error, error_kind, sent", function()
	http2.request("https://example.com/d", "POST", collect("d"), nil, "x")
	test.deliver(test.requests()[1].id, { status = 0, error = "Unable to resolve host", error_kind = "dns", sent = false })
	test.update()
	local response = take_responses()[1].response
	eq(0, response.status, "status")
	eq("", response.response, "empty body")
	eq("Unable to resolve host", response.error, "error")
	eq("dns", response.error_kind, "kind")
	eq(false, response.sent, "not sent")
	eq("table", type(response.headers), "headers table")
end)

case("unknown and repeated deliveries are dropped", function()
	local before = test.live_callbacks()
	http2.request("https://example.com/e", "GET", collect("e"))
	local id = test.requests()[1].id

	test.deliver(id + 1000, { status = 200, body = "stray" })
	test.deliver(id, { status = 200, body = "first" })
	test.deliver(id, { status = 500, body = "second" })
	test.update()

	local list = take_responses()
	eq(1, #list, "one callback")
	eq("first", list[1].response.response, "first result wins")
	eq(before, test.live_callbacks(), "callback released")
end)

case("re-entrant delivery from the platform call", function()
	http2.request("bad://reentrant", "GET", collect("r"))
	test.requests()
	test.update()
	local response = take_responses()[1].response
	eq("invalid_request", response.error_kind, "kind")
end)

case("deleted script: callback not called, released", function()
	local before = test.live_callbacks()
	http2.request("https://example.com/f", "GET", collect("f"))
	test.invalidate_all()
	test.deliver(test.requests()[1].id, { status = 200, body = "late" })
	test.update()
	eq(0, #take_responses(), "not called")
	eq(before, test.live_callbacks(), "released")
end)

case("body over the Lua memory: a failure like a broken connection, no Lua error", function()
	local before = test.live_callbacks()
	http2.request("https://example.com/big?token=secret", "POST", collect("big"), nil, "x")
	local id = test.requests()[1].id

	test.deliver(id, {
		status = 200,
		body = string.rep("x", 1024 * 1024),
		headers = { { "content-type", "application/json" } },
		url = "https://example.com/big",
		protocol = "h2",
		sent = true,
	})
	-- Lua keeps one copy of equal strings: while the source string lives, the
	-- body is pushed without an allocation
	collectgarbage("collect")
	test.update_limited(256 * 1024)

	local list = take_responses()
	eq(1, #list, "callback called once")
	local response = list[1].response
	eq(0, response.status, "status")
	eq("", response.response, "no body")
	eq("memory", response.error_kind, "kind")
	eq("Not enough memory for the response, 1048576 bytes", response.error, "error")
	eq(true, response.sent, "sent")
	eq("https://example.com/big", response.url, "url")
	eq(nil, response.protocol, "no protocol")
	eq(nil, next(response.headers), "no headers")
	eq(false, test.instance(), "instance restored")
	eq(before, test.live_callbacks(), "callback released")
	assert(test.logs():find("not enough memory for the response of", 1, true), "logged")
end)

case("no memory even for the failure: nothing raised, callback released", function()
	local before = test.live_callbacks()
	http2.request("https://example.com/none", "GET", collect("none"))
	test.deliver(test.requests()[1].id, { status = 200, body = "small", sent = true })
	test.update_limited(1)

	eq(0, #take_responses(), "not called")
	eq(false, test.instance(), "instance restored")
	eq(before, test.live_callbacks(), "callback released")
	assert(test.logs():find("failed to call the callback", 1, true), "logged")
end)

case("callback runs as its script instance, the previous one comes back", function()
	local seen
	http2.request("https://example.com/i", "GET", function(self)
		seen = test.instance() == self
	end)
	test.deliver(test.requests()[1].id, { status = 200, body = "ok", sent = true })
	test.update()

	eq(true, seen, "self is current in the callback")
	eq(false, test.instance(), "instance restored")
end)

case("timeout: the request is canceled, sent comes from the platform", function()
	-- Requests that earlier cases left unanswered expire now
	test.advance(8000)
	test.update()
	take_responses()
	test.canceled()

	local before = test.live_callbacks()

	for _, mode in ipairs({ "sent", "not_sent" }) do
		test.on_cancel(mode)
		http2.request("https://example.com/slow", "POST", collect("slow"), nil, "x", { timeout = 0.1 })
		local id = test.requests()[1].id
		test.advance(50)
		test.update()
		eq(0, #take_responses(), "nothing before the deadline")
		eq(0, #test.canceled(), "not canceled before the deadline")

		test.advance(60)
		test.update()
		local canceled = test.canceled()
		eq(1, #canceled, "canceled once")
		eq(id, canceled[1], "canceled id")
		local list = take_responses()
		eq(1, #list, "one callback")
		eq(0, list[1].response.status, "status")
		eq("timeout", list[1].response.error_kind, "kind")
		eq("timeout", list[1].response.error, "error")
		eq(mode == "sent", list[1].response.sent, "sent")

		test.deliver(id, { status = 200, body = "late", sent = true }, true)
		test.update()
		eq(0, #take_responses(), "late response dropped")
		eq(0, #test.canceled(), "not canceled twice")
	end

	eq(before, test.live_callbacks(), "callbacks released")
	test.on_cancel("sent")
end)

case("timeout: the platform reports the cancelation first, the kind stays timeout", function()
	test.on_cancel("not_sent", true)
	http2.request("https://example.com/slow", "POST", collect("slow"), nil, "x", { timeout = 0.1 })
	test.requests()
	test.advance(200)
	test.update()
	local list = take_responses()
	eq(1, #list, "one callback")
	eq("timeout", list[1].response.error_kind, "kind")
	eq(false, list[1].response.sent, "sent")
	test.canceled()
	test.on_cancel("sent")
end)

case("timeout: a pending platform delivers the result later", function()
	test.on_cancel("pending")
	http2.request("https://example.com/slow", "GET", collect("slow"), nil, nil, { timeout = 0.1 })
	local id = test.requests()[1].id
	test.advance(200)
	test.update()
	test.update()
	eq(1, #test.canceled(), "canceled once")
	eq(0, #take_responses(), "waits for the platform")
	test.deliver(id, { status = 200, body = "just made it", sent = true, url = "https://example.com/final" }, true)
	test.update()
	local response = take_responses()[1].response
	eq(0, response.status, "status")
	eq("", response.response, "no body")
	eq("timeout", response.error_kind, "kind")
	eq(true, response.sent, "sent")
	eq("https://example.com/final", response.url, "url")
	test.on_cancel("sent")
end)

case("timeout: a result that came first wins, 0 is no limit", function()
	http2.request("https://example.com/fast", "GET", collect("fast"), nil, nil, { timeout = 0.1 })
	http2.request("https://example.com/unlimited", "GET", collect("unlimited"), nil, nil, { timeout = 0 })
	local requests = test.requests()
	eq(0, requests[2].timeout_ms, "no limit")
	test.deliver(requests[1].id, { status = 200, body = "ok", sent = true })
	test.advance(24 * 3600 * 1000)
	test.update()
	local list = take_responses()
	eq(1, #list, "only the finished one")
	eq(200, list[1].response.status, "status")
	eq(0, #test.canceled(), "nothing canceled")
	test.deliver(requests[2].id, { status = 200, body = "ok", sent = true })
	test.update()
	eq("unlimited", take_responses()[1].tag, "no limit: still alive a day later")
end)

case("a failure without a text is still a failure", function()
	http2.request("https://example.com/x", "GET", collect("x"))
	test.deliver(test.requests()[1].id, { status = 0, error_kind = "memory", sent = true })
	test.update()
	local response = take_responses()[1].response
	eq("memory", response.error_kind, "kind")
	eq("memory", response.error, "error")
end)

case("path: body saved for status 200 only, through a temp file", function()
	local path = os.tmpname()
	os.remove(path)

	http2.request("https://example.com/g", "GET", collect("g"), nil, nil, { path = path })
	test.deliver(test.requests()[1].id, { status = 200, body = "file\0data", sent = true })
	test.update()

	local response = take_responses()[1].response
	eq(path, response.path, "path")
	eq(nil, response.response, "no response field")
	eq(nil, response.error, "no error")
	local file = assert(io.open(path, "rb"))
	eq("file\0data", file:read("*a"), "file content")
	file:close()
	assert(io.open(path .. "._httptmp", "rb") == nil, "temp file removed")

	http2.request("https://example.com/g", "GET", collect("g"), nil, nil, { path = path })
	test.deliver(test.requests()[1].id, { status = 404, body = "not found", sent = true })
	test.update()
	take_responses()
	file = assert(io.open(path, "rb"))
	eq("file\0data", file:read("*a"), "file untouched on 404")
	file:close()
	os.remove(path)

	http2.request("https://example.com/g", "GET", collect("g"), nil, nil, { path = "/nonexistent-dir/x/y" })
	test.deliver(test.requests()[1].id, { status = 200, body = "z", sent = true })
	test.update()
	response = take_responses()[1].response
	eq("Failed to write to temp file", response.error, "write error")
	eq("file", response.error_kind, "write error kind")
end)

case("report_progress and proxy go to http.request untouched", function()
	local cb = collect("p")
	local options = { report_progress = true }
	local a, b = http2.request("https://example.com/p", "GET", cb, nil, nil, options)
	eq("fwd1", a, "return value 1")
	eq("fwd2", b, "return value 2")
	eq(1, #forwarded, "forwarded")
	eq(6, forwarded[1].n, "argument count")
	eq("https://example.com/p", forwarded[1][1], "url")
	eq(cb, forwarded[1][3], "callback")
	eq(options, forwarded[1][6], "options")

	http2.request("https://example.com/p", "GET", cb, nil, nil, { proxy = "http://proxy:8080" })
	eq(2, #forwarded, "proxy forwarded")
	eq(0, #test.requests(), "platform untouched")
	forwarded = {}
end)

case("argument errors are lua errors, nothing leaks", function()
	local before = test.live_callbacks()
	local ok, err = pcall(http2.request, nil, "GET", collect("x"))
	assert(not ok and err:find("string expected"), err)
	ok, err = pcall(http2.request, "https://example.com/", "GET", "not a function")
	assert(not ok and err:find("function expected"), err)
	ok, err = pcall(http2.request, "https://example.com/", "GET", collect("x"), "headers")
	assert(not ok and err:find("table expected"), err)
	ok, err = pcall(http2.request, "https://example.com/", "GET", collect("x"), nil, {})
	assert(not ok and err:find("string expected"), err)
	ok, err = pcall(http2.request, "https://example.com/", "GET", collect("x"), nil, nil, { timeout = "1" })
	assert(not ok and err:find("timeout must be a number"), err)
	ok, err = pcall(http2.request, "https://example.com/", "GET", collect("x"), nil, nil, { path = 1 })
	assert(not ok and err:find("path must be a string"), err)
	eq(before, test.live_callbacks(), "no callbacks leaked")
	eq(0, #test.requests(), "nothing sent")
end)

case("log line: method, url without the query, status, protocol", function()
	test.logs()
	http2.request("https://example.com/h?api_key=secret#frag", "POST", collect("h"))
	test.deliver(test.requests()[1].id, { status = 201, body = "abc", protocol = "h2", sent = true })
	test.update()
	take_responses()
	local logs = test.logs()
	assert(logs:find("POST https://example.com/h %-> 201 h2"), logs)
	assert(not logs:find("secret"), "query not logged")
end)

case("app focus events reach the platform", function()
	test.event("deactivate")
	test.event("activate")
	local events = test.counters().activate
	eq(false, events[#events - 1], "deactivate")
	eq(true, events[#events], "activate")
end)

case("other engine events leave the platform alone", function()
	local before = #test.counters().activate

	for _, name in ipairs({ "started", "minimize", "restore", "resize", "custom", "truncated", "empty", "deleting" }) do
		test.event(name)
	end

	eq(before, #test.counters().activate, "activate calls")
end)

case("stress: 2000 results from 4 threads, each callback once", function()
	local before = test.live_callbacks()
	local count = 0
	local ids = {}

	for i = 1, 2000 do
		http2.request("https://example.com/s" .. i, "GET", function(self, id, response)
			assert(response.status == 200)
			count = count + 1
		end)
	end

	for _, r in ipairs(test.requests()) do
		table.insert(ids, r.id)
	end

	test.stress(ids, 4)
	eq(2000, count, "callbacks")
	eq(before, test.live_callbacks(), "all released")
end)

case("finalize: in flight callbacks released, calls canceled, late results dropped", function()
	http2.request("https://example.com/i", "GET", collect("i"))
	http2.request("https://example.com/j", "GET", collect("j"))
	local requests = test.requests()
	test.deliver(requests[1].id, { status = 200, body = "queued" })

	local cancels = test.counters().cancel_all
	test.finalize()
	eq(cancels + 1, test.counters().cancel_all, "cancel_all")
	eq(0, test.live_callbacks(), "every callback released")

	test.deliver(requests[2].id, { status = 200, body = "late" }, true)

	test.initialize(true, {})
	test.update()
	eq(0, #take_responses(), "nothing from the previous state")

	http2.request("https://example.com/k", "GET", collect("k"))
	local id = test.requests()[1].id
	assert(id > requests[2].id, "ids are never reused")
	test.deliver(requests[2].id, { status = 200, body = "stale id" })
	test.deliver(id, { status = 200, body = "fresh" })
	test.update()
	local list = take_responses()
	eq(1, #list, "only the fresh result")
	eq("fresh", list[1].response.response, "fresh body")
end)

case("without a native transport every call goes to http.request", function()
	test.finalize()
	test.initialize(false, {})
	eq("http", http2.backend, "backend")

	local cb = collect("n")
	http2.request("https://example.com/n", "POST", cb, { a = "b" }, "body")
	eq(1, #forwarded, "forwarded")
	eq(5, forwarded[1].n, "argument count")
	eq("body", forwarded[1][5], "body")
	eq(0, #test.requests(), "platform untouched")

	local events = #test.counters().activate
	test.event("deactivate")
	test.event("activate")
	eq(events, #test.counters().activate, "focus events not passed on")

	http = nil
	local ok, err = pcall(http2.request, "https://example.com/", "GET", cb)
	assert(not ok and err:find("http.request is not available"), err)
	test.finalize()
end)

print(passed .. " tests passed")
