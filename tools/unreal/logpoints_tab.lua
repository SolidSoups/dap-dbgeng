-- The Logpoints tab in a real Neovim config (needs its lua/plugins/dap.lua), against names.exe (call-engine-probe/build.cmd).
-- LP_ADAPTER=<adapter> [LP_OLD=1] nvim --headless -c "luafile tools/unreal/logpoints_tab.lua"
-- LP_OLD: an adapter that doesn't put the position on the event; then only the message prefix can work.
local here = vim.fs.dirname(vim.fn.fnamemodify(debug.getinfo(1, "S").source:sub(2), ":p"))
local probe = here .. "/call-engine-probe/"
local old, failed = vim.env.LP_OLD ~= nil, false
local process
local function check(ok, what)
    failed = failed or not ok
    io.write(("  %s %s\n"):format(ok and "ok  " or "FAIL", what))
end
local function finish()
    if process then
        process:kill(9)
    end
    io.write("RESULT " .. (failed and "FAIL" or "PASS") .. "\n")
    vim.cmd("qa!")
end
vim.defer_fn(function()
    check(false, "deadline")
    pcall(function() require("dap").disconnect({ terminateDebuggee = false }) end)
    vim.defer_fn(finish, 5000)
end, 90000)

local function line_of(file, text)
    for i, l in ipairs(vim.fn.readfile(file)) do
        if l:find(text, 1, true) then
            return i
        end
    end
end
local dap = require("dap") -- the real config's setup runs here
dap.adapters.dbgeng.command = vim.env.LP_ADAPTER or dap.adapters.dbgeng.command
local a, b = vim.fs.normalize(probe .. "names.cpp"), vim.fs.normalize(probe .. "names_opt.cpp")
local la, lb = line_of(a, "// WORK LINE"), line_of(b, "// OPT LATE")
local function set(file, line, message)
    vim.cmd.edit(vim.fn.fnameescape(file))
    require("dap.breakpoints").set({ log_message = message }, vim.api.nvim_get_current_buf(), line)
end
local function push(file)
    local buf = vim.fn.bufnr(file)
    local bps = require("dap.breakpoints").get(buf)
    bps[buf] = bps[buf] or {}
    dap.session():set_breakpoints(bps)
end
local events = {}
local stops = {}
dap.listeners.after.event_stopped["test"] = function(_, body)
    table.insert(stops, body.reason .. ": " .. tostring(body.description))
end
dap.listeners.after.event_output["test"] = function(_, body)
    table.insert(events, body)
end
local function tab()
    for _, buf in ipairs(vim.api.nvim_list_bufs()) do
        if vim.bo[buf].filetype == "dap-logpoints" then
            return buf, vim.api.nvim_buf_get_lines(buf, 0, -1, false)
        end
    end
    return nil, {}
end
-- the last 200 rows, as "name:line text" -> how many
local function rows()
    local seen, lines = {}, select(2, tab())
    for i = math.max(1, #lines - 200), #lines do
        local key = lines[i]:gsub("^%d+:%d+:%d+  ", "")
        seen[key] = (seen[key] or 0) + 1
    end
    return seen
end
local function fresh()
    vim.wait(700)
    events = {}
    dap.listeners.after.event_initialized["logpoints_tab"]() -- empties the tab
    vim.wait(1500)
    return rows()
end
local function only(seen, want)
    for k in pairs(seen) do
        if not want[k] then
            return false
        end
    end
    for k in pairs(want) do
        if not seen[k] then
            return false
        end
    end
    return true
end

process = vim.system({ probe .. "names.exe" }, { cwd = probe })
vim.wait(500)
set(a, la, "$LP$ SAME")
set(b, lb, "$LP$ SAME")
dap.run({ type = "dbgeng", request = "attach", name = "test", processId = process.pid, stopAtEntry = false, dbgengPath = "C:/Windows/System32/dbgeng.dll" })
check(vim.wait(20000, function() return #events > 0 and dap.session() and dap.session().initialized end), "attached, output comes")
vim.wait(1000)
io.write("  stops so far: " .. vim.inspect(stops) .. "\n")
pcall(vim.cmd, "DapViewOpen")
pcall(function() require("dap-view").show_view("logpoints") end)
vim.wait(500)
local A, B = ("names.cpp:%d  "):format(la), ("names_opt.cpp:%d  "):format(lb)

local seen = fresh()
if old then
    check(next(seen) ~= nil and not seen["?  SAME"], "prefixed lines show: " .. vim.inspect(seen))
else
    check(only(seen, { [A .. "SAME"] = true, [B .. "SAME"] = true }), "same text in two files, each in its row: " .. vim.inspect(seen))
end
local with, without, repl_lines = 0, 0, 0
for _, e in ipairs(events) do
    local marked, logpoint = e.source ~= nil and e.line ~= nil, vim.startswith(e.output or "", "$LP$ ")
    with = with + (marked and 1 or 0)
    without = without + (marked ~= logpoint and 1 or 0) -- a logpoint's line without a position, or another line with one
end
check(old and with == 0 or not old and with > 0 and without == 0, ("%d of %d events have a position"):format(with, #events))
local repl = vim.fn.bufnr("dap-repl")
for _, buf in ipairs(vim.api.nvim_list_bufs()) do
    if vim.bo[buf].filetype == "dap-repl" then
        repl = buf
    end
end
for _, l in ipairs(repl > 0 and vim.api.nvim_buf_get_lines(repl, 0, -1, false) or {}) do
    repl_lines = repl_lines + (l == "$LP$ SAME" and 1 or 0)
end
check(repl_lines > 0, "the REPL shows the bare line: " .. repl_lines)

set(b, lb, "PLAIN {input}")
push(b)
seen = fresh()
local plain, same = 0, 0
for k in pairs(seen) do
    plain = plain + (k:find(B .. "PLAIN %d+") and 1 or k:find(B, 1, true) and k:find("PLAIN", 1, true) and 1 or 0)
    same = same + (k == B .. "SAME" and 1 or 0)
end
check((plain > 0) == not old and same == 0, "a message without the prefix, edited while running: " .. vim.inspect(vim.list_slice(vim.tbl_keys(seen), 1, 4)))

vim.cmd.edit(vim.fn.fnameescape(a))
local abuf = vim.api.nvim_get_current_buf()
vim.api.nvim_buf_set_lines(abuf, 0, 0, false, { "", "", "" }) -- the signs move, the program doesn't
seen = fresh()
check(seen[("names.cpp:%d  SAME"):format(la + 3)] ~= nil and (old or not seen[A .. "SAME"]), "text typed above: the row follows the sign")
vim.api.nvim_buf_set_lines(abuf, 0, 3, false, {})
vim.bo[abuf].modified = false

-- events that aren't a logpoint's, or whose position is no good
local listen = dap.listeners.after.event_output["logpoints_tab"]
for buf, bps in pairs(require("dap.breakpoints").get()) do
    for _, bp in ipairs(bps) do
        require("dap.breakpoints").remove(buf, bp.line)
    end
end
push(a)
push(b)
vim.wait(700)
dap.listeners.after.event_initialized["logpoints_tab"]()
local function count() return vim.tbl_count(rows()) end
local empty = rows()
listen(nil, { output = "LogTemp: Display: hello\n", category = "console" })
listen(nil, { output = "Logpoint: 3 breakpoint hits passed while a function call ran.\n" })
listen(nil, { output = "only a source\n", source = { path = a } })
listen(nil, { output = "only a line\n", line = 5 })
listen(nil, { output = "no such file\n", source = { path = "C:/gone/file.cpp" }, line = 5 })
check(only(rows(), empty), "other lines don't show: " .. vim.inspect(rows()))
vim.wait(1200)
check(only(rows(), empty), "cleared logpoints print nothing")
listen(nil, { output = "$LP$ typed\r\n", source = { path = (a:gsub("/", "\\"):upper()) }, line = la })
check(rows()[A .. "typed"] == 1, "a path in other case and slashes is the open buffer: " .. vim.inspect(rows()))

vim.cmd.edit(vim.fn.fnameescape(b)) -- another file in the window, then <CR> in the tab
local buf = tab()
local win = buf and vim.fn.win_findbuf(buf)[1]
if win then
    vim.api.nvim_set_current_win(win)
    vim.api.nvim_feedkeys(vim.keycode("<CR>"), "xm", false)
    vim.wait(200)
    check(vim.api.nvim_get_current_buf() == abuf and vim.api.nvim_win_get_cursor(0)[1] == la, "<CR> jumps to the logpoint, in the same buffer")
else
    check(false, "the tab has a window")
end
dap.disconnect({ terminateDebuggee = false })
vim.wait(8000, function() return dap.session() == nil end)
vim.wait(1000)
check(vim.uv.kill(process.pid, 0) == 0, "target alive after detach")
finish()
