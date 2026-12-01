// The conjure module: what Python code uses to draw, read the keyboard and
// reach the rest of the system.

#include <string.h>

#include "py/builtin.h"
#include "py/compile.h"
#include "py/lexer.h"
#include "py/mperrno.h"
#include "py/obj.h"
#include "py/parse.h"
#include "py/runtime.h"

#include "boot.h"
#include "conjure.h"
#include "fbcon.h"
#include "frame.h"
#include "game/ember.h"
#include "gfx.h"
#include "input.h"
#include "linux/consoles.h"
#include "linux/process.h"

static bool drawing;  // a script has taken the screen over from the console

void conjure_text_mode(void) {
    if (!drawing) return;
    drawing = false;
    input_flush();  // keys pressed for the game are not meant for the prompt
    tty_flush(CONSOLE_PYTHON);
    fbcon_show(true);
}

static void need_graphics(void) {
    if (!gfx_ready()) mp_raise_msg(&mp_type_OSError, MP_ERROR_TEXT("no screen to draw on"));
}

// clear(color=0): fill the whole canvas.
static mp_obj_t conjure_clear(size_t n_args, const mp_obj_t *args) {
    gfx_clear(n_args ? mp_obj_get_int(args[0]) : 0);
    return mp_const_none;
}
static MP_DEFINE_CONST_FUN_OBJ_VAR_BETWEEN(conjure_clear_obj, 0, 1, conjure_clear);

// rect(x, y, w, h, color): a filled rectangle.
static mp_obj_t conjure_rect(size_t n_args, const mp_obj_t *args) {
    (void)n_args;
    gfx_rect(mp_obj_get_int(args[0]), mp_obj_get_int(args[1]), mp_obj_get_int(args[2]),
             mp_obj_get_int(args[3]), mp_obj_get_int(args[4]));
    return mp_const_none;
}
static MP_DEFINE_CONST_FUN_OBJ_VAR_BETWEEN(conjure_rect_obj, 5, 5, conjure_rect);

// text(x, y, string, color=0xffffff, size=1): 8x16 characters, times size.
static mp_obj_t conjure_text(size_t n_args, const mp_obj_t *args) {
    int size = n_args > 4 ? mp_obj_get_int(args[4]) : 1;
    if (size < 1) size = 1;
    gfx_text(mp_obj_get_int(args[0]), mp_obj_get_int(args[1]), mp_obj_str_get_str(args[2]),
             n_args > 3 ? mp_obj_get_int(args[3]) : 0xffffff, size);
    return mp_const_none;
}
static MP_DEFINE_CONST_FUN_OBJ_VAR_BETWEEN(conjure_text_obj, 3, 5, conjure_text);

// flip(): show the canvas and wait for the next frame (60 a second). The
// first call takes the screen over from the text console.
static mp_obj_t conjure_flip(void) {
    need_graphics();
    if (!drawing) {
        drawing = true;
        fbcon_show(false);
        gfx_begin();
    }
    gfx_present();
    frame_wait();
    input_next_frame();  // taps since the last flip become visible to key()
    conjure_poll();
    mp_handle_pending(true);
    return mp_const_none;
}
static MP_DEFINE_CONST_FUN_OBJ_0(conjure_flip_obj, conjure_flip);

// text_mode(): give the screen back to the console. Happens by itself when
// the prompt returns.
static mp_obj_t conjure_text_mode_fn(void) {
    conjure_text_mode();
    return mp_const_none;
}
static MP_DEFINE_CONST_FUN_OBJ_0(conjure_text_mode_obj, conjure_text_mode_fn);

// A key is named by its code (the KEY_ constants) or, for letters, digits
// and space, by the character itself.
static uint8_t key_code(mp_obj_t key) {
    if (!mp_obj_is_str(key)) return mp_obj_get_int(key);
    size_t len;
    const char *s = mp_obj_str_get_data(key, &len);
    char c = len == 1 ? s[0] : 0;
    if (c >= 'A' && c <= 'Z') c += 'a' - 'A';
    if (c >= 'a' && c <= 'z') return KEY_A + (c - 'a');
    if (c >= '1' && c <= '9') return KEY_1 + (c - '1');
    if (c == '0') return KEY_0;
    if (c == ' ') return KEY_SPACE;
    mp_raise_ValueError(MP_ERROR_TEXT("no such key"));
}

// key(k): is this key held down, or did it go down during the last frame?
// (So a tap shorter than a frame still counts, once.)
static mp_obj_t conjure_key(mp_obj_t key) {
    uint8_t code = key_code(key);
    return mp_obj_new_bool(input_key_down(code) || input_key_tapped(code));
}
static MP_DEFINE_CONST_FUN_OBJ_1(conjure_key_obj, conjure_key);

// read_key(): the code of the next key pressed since the last call, or 0.
static mp_obj_t conjure_read_key(void) {
    key_event_t ev;
    while (input_pop(&ev))
        if (ev.pressed) return MP_OBJ_NEW_SMALL_INT(ev.key);
    return MP_OBJ_NEW_SMALL_INT(0);
}
static MP_DEFINE_CONST_FUN_OBJ_0(conjure_read_key_obj, conjure_read_key);

// rgb(r, g, b): a colour from components 0-255.
static mp_obj_t conjure_rgb(mp_obj_t r, mp_obj_t g, mp_obj_t b) {
    return MP_OBJ_NEW_SMALL_INT(((mp_obj_get_int(r) & 0xff) << 16) | ((mp_obj_get_int(g) & 0xff) << 8) |
                                (mp_obj_get_int(b) & 0xff));
}
static MP_DEFINE_CONST_FUN_OBJ_3(conjure_rgb_obj, conjure_rgb);

// scripts(): names of the Python scripts on the boot volume.
static mp_obj_t conjure_scripts(void) {
    mp_obj_t list = mp_obj_new_list(0, NULL);
    for (unsigned i = 0; i < boot_file_count(); i++) {
        const char *name = boot_file_name(i);
        size_t len = strlen(name);
        // (Those under /boot/apps are for the other Python, the one Linux programs use.)
        if (strncmp(boot_file_path(i), "/boot/apps/", 11) == 0) continue;
        if (len > 3 && strcmp(name + len - 3, ".py") == 0) mp_obj_list_append(list, mp_obj_new_str(name, len - 3));
    }
    return list;
}
static MP_DEFINE_CONST_FUN_OBJ_0(conjure_scripts_obj, conjure_scripts);

// read(name): the contents of a file as bytes. The name is a path, or the
// name of one of the files that came on the boot volume.
static mp_obj_t conjure_read(mp_obj_t name_in) {
    uint64_t size;
    const uint8_t *data = conjure_find_file(mp_obj_str_get_str(name_in), &size);
    if (!data) mp_raise_OSError(MP_ENOENT);
    return mp_obj_new_bytes(data, size);
}
static MP_DEFINE_CONST_FUN_OBJ_1(conjure_read_obj, conjure_read);

// files(): names of everything on the boot volume that read() can open.
static mp_obj_t conjure_files(void) {
    mp_obj_t list = mp_obj_new_list(0, NULL);
    for (unsigned i = 0; i < boot_file_count(); i++) mp_obj_list_append(list, mp_obj_new_str_from_cstr(boot_file_name(i)));
    return list;
}
static MP_DEFINE_CONST_FUN_OBJ_0(conjure_files_obj, conjure_files);

// exec(name, *args): run a Linux program until it exits, with the console
// as its terminal. The name is a path, or a command to look for in /bin.
// Returns the exit status.
static mp_obj_t conjure_exec(size_t n_args, const mp_obj_t *args) {
    const char *argv[32];
    int argc = n_args < 32 ? (int)n_args : 32;
    for (int i = 0; i < argc; i++) argv[i] = mp_obj_str_get_str(args[i]);
    conjure_text_mode();
    int status = linux_run(argv[0], argc, argv);
    input_flush();
    conjure_ctrl_c_handled();
    if (status < 0) mp_raise_OSError(-status);
    return MP_OBJ_NEW_SMALL_INT(status);
}
static MP_DEFINE_CONST_FUN_OBJ_VAR_BETWEEN(conjure_exec_obj, 1, 32, conjure_exec);

// columns(): how many characters fit on a line of the text console.
// trace(on): log every system call Linux programs make to the serial port.
// A debugging aid: it shows what a program was doing when it gave up.
static mp_obj_t conjure_trace(mp_obj_t on) {
    linux_trace = mp_obj_is_true(on);
    return mp_const_none;
}
static MP_DEFINE_CONST_FUN_OBJ_1(conjure_trace_obj, conjure_trace);

// console(n): show console n (1 to 4).
static mp_obj_t conjure_console(mp_obj_t n) {
    console_switch(mp_obj_get_int(n) - 1);
    return mp_const_none;
}
static MP_DEFINE_CONST_FUN_OBJ_1(conjure_console_obj, conjure_console);

static mp_obj_t conjure_columns(void) {
    return MP_OBJ_NEW_SMALL_INT(fbcon_columns());
}
static MP_DEFINE_CONST_FUN_OBJ_0(conjure_columns_obj, conjure_columns);

// run(name): run a Python script, afresh each time. The name is a path
// ("/home/game") or one of the scripts from the boot volume ("rain").
static mp_obj_t conjure_run(mp_obj_t name_in) {
    size_t len;
    const char *name = mp_obj_str_get_data(name_in, &len);
    char file[256];
    if (len + 4 > sizeof file) mp_raise_OSError(MP_ENOENT);
    memcpy(file, name, len);
    file[len] = '\0';
    if (len < 3 || strcmp(file + len - 3, ".py") != 0) strcat(file, ".py");

    mp_lexer_t *lex = mp_lexer_new_from_file(qstr_from_str(file));
    mp_obj_t globals = mp_obj_new_dict(0);
    mp_obj_dict_store(globals, MP_OBJ_NEW_QSTR(MP_QSTR___name__), MP_OBJ_NEW_QSTR(MP_QSTR___main__));
    mp_parse_compile_execute(lex, MP_PARSE_FILE_INPUT, MP_OBJ_TO_PTR(globals), MP_OBJ_TO_PTR(globals));
    return mp_const_none;
}
static MP_DEFINE_CONST_FUN_OBJ_1(conjure_run_obj, conjure_run);

// ember(): play the built-in game.
static mp_obj_t conjure_ember(void) {
    need_graphics();
    conjure_text_mode();
    fbcon_show(false);
    ember_run();
    input_flush();
    tty_flush(CONSOLE_PYTHON);
    fbcon_show(true);
    return mp_const_none;
}
static MP_DEFINE_CONST_FUN_OBJ_0(conjure_ember_obj, conjure_ember);

MP_DECLARE_CONST_FUN_OBJ_0(conjure_net_obj);  // net.c
MP_DECLARE_CONST_FUN_OBJ_VAR_BETWEEN(conjure_listdir_obj);  // modfile.c
MP_DECLARE_CONST_FUN_OBJ_1(conjure_remove_obj);
MP_DECLARE_CONST_FUN_OBJ_1(conjure_mkdir_obj);

static const mp_rom_map_elem_t conjure_globals_table[] = {
    {MP_ROM_QSTR(MP_QSTR___name__), MP_ROM_QSTR(MP_QSTR_conjure)},
    {MP_ROM_QSTR(MP_QSTR_WIDTH), MP_ROM_INT(GFX_W)},
    {MP_ROM_QSTR(MP_QSTR_HEIGHT), MP_ROM_INT(GFX_H)},
    {MP_ROM_QSTR(MP_QSTR_clear), MP_ROM_PTR(&conjure_clear_obj)},
    {MP_ROM_QSTR(MP_QSTR_rect), MP_ROM_PTR(&conjure_rect_obj)},
    {MP_ROM_QSTR(MP_QSTR_text), MP_ROM_PTR(&conjure_text_obj)},
    {MP_ROM_QSTR(MP_QSTR_flip), MP_ROM_PTR(&conjure_flip_obj)},
    {MP_ROM_QSTR(MP_QSTR_text_mode), MP_ROM_PTR(&conjure_text_mode_obj)},
    {MP_ROM_QSTR(MP_QSTR_key), MP_ROM_PTR(&conjure_key_obj)},
    {MP_ROM_QSTR(MP_QSTR_read_key), MP_ROM_PTR(&conjure_read_key_obj)},
    {MP_ROM_QSTR(MP_QSTR_rgb), MP_ROM_PTR(&conjure_rgb_obj)},
    {MP_ROM_QSTR(MP_QSTR_scripts), MP_ROM_PTR(&conjure_scripts_obj)},
    {MP_ROM_QSTR(MP_QSTR_run), MP_ROM_PTR(&conjure_run_obj)},
    {MP_ROM_QSTR(MP_QSTR_read), MP_ROM_PTR(&conjure_read_obj)},
    {MP_ROM_QSTR(MP_QSTR_files), MP_ROM_PTR(&conjure_files_obj)},
    {MP_ROM_QSTR(MP_QSTR_columns), MP_ROM_PTR(&conjure_columns_obj)},
    {MP_ROM_QSTR(MP_QSTR_exec), MP_ROM_PTR(&conjure_exec_obj)},
    {MP_ROM_QSTR(MP_QSTR_trace), MP_ROM_PTR(&conjure_trace_obj)},
    {MP_ROM_QSTR(MP_QSTR_console), MP_ROM_PTR(&conjure_console_obj)},
    {MP_ROM_QSTR(MP_QSTR_listdir), MP_ROM_PTR(&conjure_listdir_obj)},
    {MP_ROM_QSTR(MP_QSTR_remove), MP_ROM_PTR(&conjure_remove_obj)},
    {MP_ROM_QSTR(MP_QSTR_mkdir), MP_ROM_PTR(&conjure_mkdir_obj)},
    {MP_ROM_QSTR(MP_QSTR_ember), MP_ROM_PTR(&conjure_ember_obj)},
    {MP_ROM_QSTR(MP_QSTR_net), MP_ROM_PTR(&conjure_net_obj)},
    {MP_ROM_QSTR(MP_QSTR_KEY_UP), MP_ROM_INT(KEY_UP)},
    {MP_ROM_QSTR(MP_QSTR_KEY_DOWN), MP_ROM_INT(KEY_DOWN)},
    {MP_ROM_QSTR(MP_QSTR_KEY_LEFT), MP_ROM_INT(KEY_LEFT)},
    {MP_ROM_QSTR(MP_QSTR_KEY_RIGHT), MP_ROM_INT(KEY_RIGHT)},
    {MP_ROM_QSTR(MP_QSTR_KEY_SPACE), MP_ROM_INT(KEY_SPACE)},
    {MP_ROM_QSTR(MP_QSTR_KEY_ENTER), MP_ROM_INT(KEY_ENTER)},
    {MP_ROM_QSTR(MP_QSTR_KEY_ESC), MP_ROM_INT(KEY_ESC)},
};
static MP_DEFINE_CONST_DICT(conjure_globals, conjure_globals_table);

const mp_obj_module_t conjure_module = {
    .base = {&mp_type_module},
    .globals = (mp_obj_dict_t *)&conjure_globals,
};
MP_REGISTER_MODULE(MP_QSTR_conjure, conjure_module);
