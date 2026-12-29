// What Lua is built with on Pimix, by way of the file it includes for that: a prompt with the
// shell's line editor, and a limit to suit the memory it has.
#ifndef PIMIX_LUA_H
#define PIMIX_LUA_H

struct lua_State;

// how deep calls between Lua and C may be nested, which depends on the memory there is
extern unsigned lua_most_c_calls;
#define LUAI_MAXCCALLS lua_most_c_calls

#define LUA_PROMPT2 ">> "
#define LUA_MAXINPUT 512

// where the card has libraries
#undef LUA_PATH_DEFAULT
#define LUA_PATH_DEFAULT "/usr/lib/lua/?.lua;/usr/lib/lua/?/init.lua;./?.lua;./?/init.lua"
// none can be loaded, so this only keeps the message about a missing module short
#undef LUA_CPATH_DEFAULT
#define LUA_CPATH_DEFAULT "./?.so"

void prompt_start(struct lua_State *L);
// A line that was typed, in buffer or in memory that lasts until the next call; NULL at the end.
char *prompt_read(char *buffer, const char *prompt);
void prompt_keep(const char *line);

#define lua_initreadline(L) prompt_start(L)
#define lua_readline(buffer, prompt) prompt_read(buffer, prompt)
#define lua_saveline(line) prompt_keep(line)
#define lua_freeline(line) ((void)(line))

#endif
