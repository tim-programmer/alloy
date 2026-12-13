-- Load with :luafile editors/neovim.lua or copy into your Neovim config.
-- Set vim.g.alloyc to an absolute compiler path if alloyc is not on PATH.
vim.filetype.add({ extension = { alloy = "alloy" } })
vim.api.nvim_create_autocmd("FileType", {
  pattern = "alloy",
  group = vim.api.nvim_create_augroup("Alloy", { clear = true }),
  callback = function(event)
    local buf = event.buf
    local root = vim.fs.root(buf, { "build.alloy", ".git" }) or vim.fn.getcwd()
    local cmd = { vim.g.alloyc or "alloyc", "lsp" }
    if vim.g.alloy_target then
      table.insert(cmd, "--target=" .. vim.g.alloy_target)
    end
    vim.lsp.start({ name = "alloy", cmd = cmd, root_dir = root }, { bufnr = buf })
    vim.bo[buf].omnifunc = "v:lua.vim.lsp.omnifunc"
    vim.keymap.set("n", "gd", vim.lsp.buf.definition, { buffer = buf })
    vim.keymap.set("n", "K", vim.lsp.buf.hover, { buffer = buf })
  end,
})
