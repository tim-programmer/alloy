" Alloy syntax. editors/neovim.lua adds this folder to the runtime path.
if exists("b:current_syntax")
  finish
endif
syn keyword alloyStatement return match defer break continue
syn keyword alloyConditional if else
syn keyword alloyRepeat while for in
syn keyword alloyStructure struct enum union
syn keyword alloyStorage mut dyn
syn keyword alloyBoolean true false
syn keyword alloyConstant null
syn keyword alloyType i8 i16 i32 i64 isize u8 u16 u32 u64 usize f32 f64 int uint c_long c_ulong bool void
syn keyword alloyType Option Result Self
syn keyword alloyTodo contained TODO FIXME
syn match alloyFunction /\<\h\w*\ze\s*(/
syn match alloyFunction /\<\h\w*\ze\s*::\s*(\s*\()\|mut\>\|\h\w*\s*:\)/
syn match alloyTypeName /\<\h\w*\ze\s*::\s*\(struct\|enum\|union\)\>/
syn match alloyDirective /#\h\w*/
syn match alloyKeyword /\<critical\ze\s*{/
syn match alloyKeyword /\<await\ze\s\+\h/
syn match alloyNumber /\<\d\+\>\|\<0x\x\+\>/
syn match alloyFloat /\<\d\+\(\.\d\+\([eE][-+]\=\d\+\)\=f\=\|[eE][-+]\=\d\+f\=\|f\)\>/
syn match alloyEscape contained /\\\([nrt0\\"]\|x\x\x\)/
syn region alloyString start=/"/ skip=/\\./ end=/"/ oneline contains=alloyEscape
syn match alloyComment /\/\/.*/ contains=alloyTodo,@Spell
syn match alloyDocumentation /\/\/[\/!].*/ contains=@Spell
syn region alloyComment start=/\/\*/ end=/\*\// contains=alloyTodo,@Spell

hi def link alloyStatement Statement
hi def link alloyConditional Conditional
hi def link alloyRepeat Repeat
hi def link alloyKeyword Keyword
hi def link alloyStructure Structure
hi def link alloyStorage StorageClass
hi def link alloyBoolean Boolean
hi def link alloyConstant Constant
hi def link alloyType Type
hi def link alloyTypeName Type
hi def link alloyTodo Todo
hi def link alloyFunction Function
hi def link alloyDirective PreProc
hi def link alloyNumber Number
hi def link alloyFloat Float
hi def link alloyEscape SpecialChar
hi def link alloyString String
hi def link alloyComment Comment
hi def link alloyDocumentation SpecialComment
let b:current_syntax = "alloy"
