-- Load with :luafile editors/neovim.lua, or copy it into your Neovim config
-- together with the nvim folder next to it.
-- Set vim.g.alloyc to an absolute compiler path if alloyc is not on PATH.
local here = vim.fs.dirname(vim.fn.fnamemodify(debug.getinfo(1, "S").source:sub(2), ":p"))
vim.opt.runtimepath:append(here .. "/nvim")
vim.filetype.add({ extension = { alloy = "alloy" } })
vim.api.nvim_create_autocmd("FileType", {
  pattern = "alloy",
  group = vim.api.nvim_create_augroup("Alloy", { clear = true }),
  callback = function(event)
    local buf = event.buf
    vim.bo[buf].commentstring = "// %s"
    local root = vim.fs.root(buf, { "build.alloy", ".git" }) or vim.fn.getcwd()
    local cmd = { vim.g.alloyc or "alloyc", "lsp" }
    if vim.g.alloy_target then
      table.insert(cmd, "--target=" .. vim.g.alloy_target)
    end
    if vim.g.alloy_cpu then
      table.insert(cmd, "--cpu=" .. vim.g.alloy_cpu)
    end
    if vim.g.alloy_float_abi then
      table.insert(cmd, "--float-abi=" .. vim.g.alloy_float_abi)
    end
    -- Such as { "-Iinclude", "-DFW_UNIT_TEST=1" }, for the headers of #c_import.
    vim.list_extend(cmd, vim.g.alloy_header_options or {})
    vim.lsp.start({ name = "alloy", cmd = cmd, cmd_cwd = root, root_dir = root }, { bufnr = buf })
    vim.bo[buf].omnifunc = "v:lua.vim.lsp.omnifunc"
    vim.keymap.set("n", "gd", vim.lsp.buf.definition, { buffer = buf })
    vim.keymap.set("n", "K", vim.lsp.buf.hover, { buffer = buf })
  end,
})
