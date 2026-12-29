#include <ctype.h>
#include <dirent.h>
#include <locale.h>
#include <ncurses.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#define MAX_FILES 4096
#define MAX_PATH 1024

typedef struct {
    char name[256];
    int is_dir;
} FileItem;

FileItem files[MAX_FILES];

int file_count = 0;
int selected = 0;
int offset = 0;

char current_path[MAX_PATH];

int show_hidden = 0;
volatile int resized = 0;

WINDOW *left_win, *right_win;

/* ---------------- RESIZE ---------------- */
void handle_resize(int sig) {
    (void)sig;
    resized = 1;
}

/* ---------------- PATH ---------------- */
void join_path(char *out, const char *a, const char *b) {
    snprintf(out, MAX_PATH, "%s/%s", a, b);
}

/* ---------------- TRIM ---------------- */
void trim_name(char *out, const char *in, int max_len) {
    int len = strlen(in);

    if (max_len <= 0) {
        out[0] = '\0';
        return;
    }

    if (len <= max_len) {
        strncpy(out, in, max_len);
        out[max_len] = '\0';
        return;
    }

    if (max_len < 4) {
        strncpy(out, in, max_len);
        out[max_len] = '\0';
        return;
    }

    strncpy(out, in, max_len - 3);
    strcpy(out + max_len - 3, "...");
}

/* ---------------- FILE TYPE DETECT ---------------- */
int is_image(const char *n) {
    const char *e = strrchr(n, '.');
    if (!e) return 0;
    return !strcmp(e, ".png") || !strcmp(e, ".jpg") ||
           !strcmp(e, ".jpeg") || !strcmp(e, ".webp") ||
           !strcmp(e, ".bmp");
}

int is_video(const char *n) {
    const char *e = strrchr(n, '.');
    if (!e) return 0;
    return !strcmp(e, ".mp4") || !strcmp(e, ".mkv") ||
           !strcmp(e, ".mov") || !strcmp(e, ".avi");
}

int is_music(const char *n) {
    const char *e = strrchr(n, '.');
    if (!e) return 0;
    return !strcmp(e, ".mp3") || !strcmp(e, ".wav") ||
           !strcmp(e, ".flac") || !strcmp(e, ".aac");
}

/* ---------------- SORT ---------------- */
int cmp_items(const void *a, const void *b) {
    const FileItem *fa = (const FileItem *)a;
    const FileItem *fb = (const FileItem *)b;

    if (!strcmp(fa->name, "..")) return -1;
    if (!strcmp(fb->name, "..")) return 1;

    if (fa->is_dir != fb->is_dir)
        return fb->is_dir - fa->is_dir;

    return strcasecmp(fa->name, fb->name);
}

/* ---------------- LOAD DIR ---------------- */
void load_dir(const char *path) {
    DIR *dir = opendir(path);
    if (!dir) return;

    struct dirent *entry;
    struct stat st;

    file_count = 0;

    strcpy(files[file_count].name, "..");
    files[file_count].is_dir = 1;
    file_count++;

    while ((entry = readdir(dir)) != NULL) {

        if (!strcmp(entry->d_name, "."))
            continue;

        if (!show_hidden && entry->d_name[0] == '.')
            continue;

        if (file_count >= MAX_FILES)
            break;

        char full[MAX_PATH];
        snprintf(full, MAX_PATH, "%s/%s", path, entry->d_name);

        if (stat(full, &st) == 0)
            files[file_count].is_dir = S_ISDIR(st.st_mode);
        else
            files[file_count].is_dir = 0;

        strncpy(files[file_count].name, entry->d_name, 255);
        files[file_count].name[255] = '\0';

        file_count++;
    }

    closedir(dir);
    qsort(&files[1], file_count - 1, sizeof(FileItem), cmp_items);
}

/* ---------------- OPEN FILE ---------------- */
void open_file(const char *path) {
    if (fork() == 0) {
        execlp("xdg-open", "xdg-open", path, NULL);
        exit(0);
    }
}

/* ---------------- COLORS ---------------- */
void init_colors() {
    start_color();
    use_default_colors();

    init_pair(1, COLOR_CYAN, -1);
    init_pair(2, COLOR_WHITE, -1);
    init_pair(3, COLOR_GREEN, -1);
    init_pair(4, COLOR_MAGENTA, -1);
    init_pair(5, COLOR_YELLOW, -1);
}

/* ---------------- WINDOWS ---------------- */
void recreate_windows() {
    if (left_win) delwin(left_win);
    if (right_win) delwin(right_win);

    int h, w;
    getmaxyx(stdscr, h, w);

    int left_w = w * 70 / 100;

    left_win = newwin(h - 1, left_w, 0, 0);
    right_win = newwin(h - 1, w - left_w, 0, left_w);

    clear();
    refresh();
}

/* ---------------- DRAW LEFT ---------------- */
void draw_left() {
    werase(left_win);
    box(left_win, 0, 0);

    int h, w;
    getmaxyx(left_win, h, w);

    mvwprintw(left_win, 1, 2, "FILES: %s", current_path);

    int max_visible = h - 4;

    if (selected < offset) offset = selected;
    if (selected >= offset + max_visible)
        offset = selected - max_visible + 1;

    for (int i = 0; i < max_visible; i++) {
        int idx = i + offset;
        if (idx >= file_count) break;

        const char *icon = "FILE";
        int color = 2;

        if (files[idx].is_dir) {
            icon = "";
            color = 1;
        } else if (is_image(files[idx].name)) {
            icon = "";
            color = 5;
        } else if (is_video(files[idx].name)) {
            icon = "󰕧";
            color = 4;
        } else if (is_music(files[idx].name)) {
            icon = "󰎈";
            color = 3;
        }

        char shown[256];
        trim_name(shown, files[idx].name, w - 10);

        if (idx == selected)
            wattron(left_win, A_REVERSE);

        wattron(left_win, COLOR_PAIR(color));
        mvwprintw(left_win, i + 3, 2, "%s  %s", icon, shown);
        wattroff(left_win, COLOR_PAIR(color));

        if (idx == selected)
            wattroff(left_win, A_REVERSE);
    }

    wrefresh(left_win);
}

/* ---------------- DRAW RIGHT ---------------- */
void draw_right() {
    werase(right_win);
    box(right_win, 0, 0);

    int h, w;
    getmaxyx(right_win, h, w);

    mvwprintw(right_win, 1, 2, "INFO PANEL");

    char p[256];
    trim_name(p, current_path, w - 5);
    mvwprintw(right_win, 3, 2, "%s", p);

    mvwprintw(right_win, 5, 2, "Files: %d", file_count);

    /* FIXED: SAFE AUTO-FIT SELECTED NAME */
    if (file_count > 0) {
        char n[256];
        const char *label = "Selected: ";
        int safe_width = w - 4 - strlen(label);

        if (safe_width < 5) safe_width = 5;

        trim_name(n, files[selected].name, safe_width);

        mvwprintw(right_win, 7, 2, "%s%s", label, n);
    }

    mvwprintw(right_win, h - 2, 2,
              "Hidden: %s (Ctrl+H)",
              show_hidden ? "ON" : "OFF");

    wrefresh(right_win);
}

/* ---------------- OPEN SELECTED ---------------- */
void open_selected() {
    char path[MAX_PATH];

    if (!strcmp(files[selected].name, "..")) {
        chdir("..");
        getcwd(current_path, sizeof(current_path));
        load_dir(current_path);
        selected = 0;
        offset = 0;
        return;
    }

    join_path(path, current_path, files[selected].name);

    if (files[selected].is_dir) {
        if (chdir(path) == 0) {
            getcwd(current_path, sizeof(current_path));
            load_dir(current_path);
            selected = 0;
            offset = 0;
        }
    } else {
        open_file(path);
    }
}

/* ---------------- MAIN ---------------- */
int main() {
    setlocale(LC_ALL, "");

    initscr();
    noecho();
    cbreak();
    keypad(stdscr, TRUE);
    curs_set(0);

    signal(SIGWINCH, handle_resize);

    init_colors();

    getcwd(current_path, sizeof(current_path));
    load_dir(current_path);

    recreate_windows();

    while (1) {

        if (resized) {
            resized = 0;
            endwin();
            refresh();
            recreate_windows();
        }

        draw_left();
        draw_right();

        int ch = getch();

        switch (ch) {

        case 'q':
            endwin();
            return 0;

        case KEY_UP:
            selected = (selected - 1 + file_count) % file_count;
            break;

        case KEY_DOWN:
            selected = (selected + 1) % file_count;
            break;

        case 10:
            open_selected();
            break;

        case 8:   // Ctrl + H
            show_hidden = !show_hidden;
            load_dir(current_path);
            selected = 0;
            offset = 0;
            break;

        case KEY_BACKSPACE:
        case 127:
            chdir("..");
            getcwd(current_path, sizeof(current_path));
            load_dir(current_path);
            selected = 0;
            offset = 0;
            break;
        }
    }

    endwin();
    return 0;
}

// #include <ctype.h>
// #include <dirent.h>
// #include <locale.h>
// #include <ncurses.h>
// #include <signal.h>
// #include <stdio.h>
// #include <stdlib.h>
// #include <string.h>
// #include <sys/stat.h>
// #include <unistd.h>

// #define MAX_FILES 4096
// #define MAX_PATH 1024

// typedef struct {
//     char name[256];
//     int is_dir;
// } FileItem;

// FileItem files[MAX_FILES];

// int file_count = 0;
// int selected = 0;
// int offset = 0;

// char current_path[MAX_PATH];

// int show_hidden = 0;   // DEFAULT: hidden files OFF
// volatile int resized = 0;

// WINDOW *left_win, *right_win;

// /* ---------------- RESIZE ---------------- */
// void handle_resize(int sig) {
//     (void)sig;
//     resized = 1;
// }

// /* ---------------- PATH ---------------- */
// void join_path(char *out, const char *a, const char *b) {
//     snprintf(out, MAX_PATH, "%s/%s", a, b);
// }

// /* ---------------- TRIM ---------------- */
// void trim_name(char *out, const char *in, int max_len) {
//     int len = strlen(in);

//     if (len <= max_len) {
//         strncpy(out, in, max_len);
//         out[max_len] = '\0';
//         return;
//     }

//     strncpy(out, in, max_len - 3);
//     strcpy(out + max_len - 3, "...");
// }

// /* ---------------- FILE TYPE DETECT ---------------- */
// int is_image(const char *n) {
//     const char *e = strrchr(n, '.');
//     if (!e) return 0;
//     return !strcmp(e, ".png") || !strcmp(e, ".jpg") ||
//            !strcmp(e, ".jpeg") || !strcmp(e, ".webp") ||
//            !strcmp(e, ".bmp");
// }

// int is_video(const char *n) {
//     const char *e = strrchr(n, '.');
//     if (!e) return 0;
//     return !strcmp(e, ".mp4") || !strcmp(e, ".mkv") ||
//            !strcmp(e, ".mov") || !strcmp(e, ".avi");
// }

// int is_music(const char *n) {
//     const char *e = strrchr(n, '.');
//     if (!e) return 0;
//     return !strcmp(e, ".mp3") || !strcmp(e, ".wav") ||
//            !strcmp(e, ".flac") || !strcmp(e, ".aac");
// }

// /* ---------------- SORT ---------------- */
// int cmp_items(const void *a, const void *b) {
//     const FileItem *fa = (const FileItem *)a;
//     const FileItem *fb = (const FileItem *)b;

//     if (!strcmp(fa->name, "..")) return -1;
//     if (!strcmp(fb->name, "..")) return 1;

//     if (fa->is_dir != fb->is_dir)
//         return fb->is_dir - fa->is_dir;

//     return strcasecmp(fa->name, fb->name);
// }

// /* ---------------- LOAD DIR ---------------- */
// void load_dir(const char *path) {
//     DIR *dir = opendir(path);
//     if (!dir) return;

//     struct dirent *entry;
//     struct stat st;

//     file_count = 0;

//     strcpy(files[file_count].name, "..");
//     files[file_count].is_dir = 1;
//     file_count++;

//     while ((entry = readdir(dir)) != NULL) {

//         if (!strcmp(entry->d_name, "."))
//             continue;

//         // HIDDEN FILE LOGIC (FIXED DEFAULT BEHAVIOR)
//         if (!show_hidden && entry->d_name[0] == '.')
//             continue;

//         if (file_count >= MAX_FILES)
//             break;

//         char full[MAX_PATH];
//         snprintf(full, MAX_PATH, "%s/%s", path, entry->d_name);

//         if (stat(full, &st) == 0)
//             files[file_count].is_dir = S_ISDIR(st.st_mode);
//         else
//             files[file_count].is_dir = 0;

//         strncpy(files[file_count].name, entry->d_name, 255);
//         files[file_count].name[255] = '\0';

//         file_count++;
//     }

//     closedir(dir);
//     qsort(&files[1], file_count - 1, sizeof(FileItem), cmp_items);
// }

// /* ---------------- OPEN FILE ---------------- */
// void open_file(const char *path) {
//     if (fork() == 0) {
//         execlp("xdg-open", "xdg-open", path, NULL);
//         exit(0);
//     }
// }

// /* ---------------- COLORS ---------------- */
// void init_colors() {
//     start_color();
//     use_default_colors();

//     init_pair(1, COLOR_CYAN, -1);
//     init_pair(2, COLOR_WHITE, -1);
//     init_pair(3, COLOR_GREEN, -1);
//     init_pair(4, COLOR_MAGENTA, -1);
//     init_pair(5, COLOR_YELLOW, -1);
// }

// /* ---------------- WINDOWS ---------------- */
// void recreate_windows() {
//     if (left_win) delwin(left_win);
//     if (right_win) delwin(right_win);

//     int h, w;
//     getmaxyx(stdscr, h, w);

//     int left_w = w * 70 / 100;

//     left_win = newwin(h - 1, left_w, 0, 0);
//     right_win = newwin(h - 1, w - left_w, 0, left_w);

//     clear();
//     refresh();
// }

// /* ---------------- DRAW LEFT ---------------- */
// void draw_left() {
//     werase(left_win);
//     box(left_win, 0, 0);

//     int h, w;
//     getmaxyx(left_win, h, w);

//     mvwprintw(left_win, 1, 2, "FILES: %s", current_path);

//     int max_visible = h - 4;

//     if (selected < offset) offset = selected;
//     if (selected >= offset + max_visible)
//         offset = selected - max_visible + 1;

//     for (int i = 0; i < max_visible; i++) {
//         int idx = i + offset;
//         if (idx >= file_count) break;

//         const char *icon = "FILE";
//         int color = 2;

//         if (files[idx].is_dir) {
//             icon = "";
//             color = 1;
//         } else if (is_image(files[idx].name)) {
//             icon = "";
//             color = 5;
//         } else if (is_video(files[idx].name)) {
//             icon = "󰕧";
//             color = 4;
//         } else if (is_music(files[idx].name)) {
//             icon = "󰎈";
//             color = 3;
//         }

//         char shown[256];
//         trim_name(shown, files[idx].name, w - 10);

//         if (idx == selected)
//             wattron(left_win, A_REVERSE);

//         wattron(left_win, COLOR_PAIR(color));
//         mvwprintw(left_win, i + 3, 2, "%s  %s", icon, shown);
//         wattroff(left_win, COLOR_PAIR(color));

//         if (idx == selected)
//             wattroff(left_win, A_REVERSE);
//     }

//     wrefresh(left_win);
// }

// /* ---------------- DRAW RIGHT ---------------- */
// void draw_right() {
//     werase(right_win);
//     box(right_win, 0, 0);

//     int h, w;
//     getmaxyx(right_win, h, w);

//     mvwprintw(right_win, 1, 2, "INFO PANEL");

//     char p[256];
//     trim_name(p, current_path, w - 5);
//     mvwprintw(right_win, 3, 2, "%s", p);

//     mvwprintw(right_win, 5, 2, "Files: %d", file_count);

//     if (file_count > 0) {
//         char n[256];
//         trim_name(n, files[selected].name, w - 5);
//         mvwprintw(right_win, 7, 2, "Selected: %s", n);
//     }

//     mvwprintw(right_win, h - 2, 2,
//               "Hidden: %s (Ctrl+H)",
//               show_hidden ? "ON" : "OFF");

//     wrefresh(right_win);
// }

// /* ---------------- OPEN SELECTED ---------------- */
// void open_selected() {
//     char path[MAX_PATH];

//     if (!strcmp(files[selected].name, "..")) {
//         chdir("..");
//         getcwd(current_path, sizeof(current_path));
//         load_dir(current_path);
//         selected = 0;
//         offset = 0;
//         return;
//     }

//     join_path(path, current_path, files[selected].name);

//     if (files[selected].is_dir) {
//         if (chdir(path) == 0) {
//             getcwd(current_path, sizeof(current_path));
//             load_dir(current_path);
//             selected = 0;
//             offset = 0;
//         }
//     } else {
//         open_file(path);
//     }
// }

// /* ---------------- MAIN ---------------- */
// int main() {
//     setlocale(LC_ALL, "");

//     initscr();
//     noecho();
//     cbreak();
//     keypad(stdscr, TRUE);
//     curs_set(0);

//     signal(SIGWINCH, handle_resize);

//     init_colors();

//     getcwd(current_path, sizeof(current_path));
//     load_dir(current_path);

//     recreate_windows();

//     while (1) {

//         if (resized) {
//             resized = 0;
//             endwin();
//             refresh();
//             recreate_windows();
//         }

//         draw_left();
//         draw_right();

//         int ch = getch();

//         switch (ch) {

//         case 'q':
//             endwin();
//             return 0;

//         case KEY_UP:
//             selected = (selected - 1 + file_count) % file_count;
//             break;

//         case KEY_DOWN:
//             selected = (selected + 1) % file_count;
//             break;

//         case 10:
//             open_selected();
//             break;

//         // CTRL + H toggle hidden files
//         case 8:
//             show_hidden = !show_hidden;
//             load_dir(current_path);
//             selected = 0;
//             offset = 0;
//             break;

//         case KEY_BACKSPACE:
//         case 127:
//             chdir("..");
//             getcwd(current_path, sizeof(current_path));
//             load_dir(current_path);
//             selected = 0;
//             offset = 0;
//             break;
//         }
//     }

//     endwin();
//     return 0;
// }

// #include <ctype.h>
// #include <dirent.h>
// #include <ncurses.h>
// #include <signal.h>
// #include <stdio.h>
// #include <stdlib.h>
// #include <string.h>
// #include <sys/stat.h>
// #include <unistd.h>

// #define MAX_FILES 4096
// #define MAX_PATH 1024

// typedef struct {
//   char name[256];
//   int is_dir;
// } FileItem;

// FileItem files[MAX_FILES];

// int file_count = 0;
// int selected = 0;
// int offset = 0;

// char current_path[MAX_PATH];

// int show_hidden = 0;
// volatile int resized = 0;

// WINDOW *left_win, *right_win;

// /* ---------------- RESIZE ---------------- */
// void handle_resize(int sig) {
//   (void)sig;
//   resized = 1;
// }

// /* ---------------- PATH JOIN ---------------- */
// void join_path(char *out, const char *a, const char *b) {
//   snprintf(out, MAX_PATH, "%s/%s", a, b);
// }

// /* ---------------- TRIM NAME ---------------- */
// void trim_name(char *out, const char *in, int max_len) {
//   int len = strlen(in);

//   if (len <= max_len) {
//     strncpy(out, in, max_len);
//     out[max_len] = '\0';
//     return;
//   }

//   if (max_len <= 3) {
//     strncpy(out, in, max_len);
//     out[max_len] = '\0';
//     return;
//   }

//   strncpy(out, in, max_len - 3);
//   strcpy(out + max_len - 3, "...");
// }

// /* ---------------- FILE TYPES ---------------- */
// int is_image(const char *n) {
//   const char *e = strrchr(n, '.');
//   if (!e)
//     return 0;
//   return !strcmp(e, ".png") || !strcmp(e, ".jpg") || !strcmp(e, ".jpeg") ||
//          !strcmp(e, ".webp") || !strcmp(e, ".bmp");
// }

// int is_video(const char *n) {
//   const char *e = strrchr(n, '.');
//   if (!e)
//     return 0;
//   return !strcmp(e, ".mp4") || !strcmp(e, ".mkv") || !strcmp(e, ".mov") ||
//          !strcmp(e, ".avi");
// }

// int is_music(const char *n) {
//   const char *e = strrchr(n, '.');
//   if (!e)
//     return 0;
//   return !strcmp(e, ".mp3") || !strcmp(e, ".wav") || !strcmp(e, ".flac") ||
//          !strcmp(e, ".aac");
// }

// /* ---------------- SORT (FOLDERS FIRST + A-Z) ---------------- */
// int cmp_items(const void *a, const void *b) {
//   const FileItem *fa = (const FileItem *)a;
//   const FileItem *fb = (const FileItem *)b;

//   if (!strcmp(fa->name, ".."))
//     return -1;
//   if (!strcmp(fb->name, ".."))
//     return 1;

//   if (fa->is_dir != fb->is_dir)
//     return fb->is_dir - fa->is_dir;

//   const char *s1 = fa->name;
//   const char *s2 = fb->name;

//   while (*s1 && *s2) {
//     char c1 = tolower(*s1);
//     char c2 = tolower(*s2);

//     if (c1 != c2)
//       return c1 - c2;

//     s1++;
//     s2++;
//   }

//   return strlen(s1) - strlen(s2);
// }

// /* ---------------- LOAD DIRECTORY ---------------- */
// void load_dir(const char *path) {
//   DIR *dir = opendir(path);
//   if (!dir)
//     return;

//   struct dirent *entry;
//   struct stat st;

//   file_count = 0;

//   strcpy(files[file_count].name, "..");
//   files[file_count].is_dir = 1;
//   file_count++;

//   while ((entry = readdir(dir)) != NULL) {

//     if (!strcmp(entry->d_name, "."))
//       continue;

//     if (!show_hidden && entry->d_name[0] == '.')
//       continue;

//     if (file_count >= MAX_FILES)
//       break;

//     char full[MAX_PATH];
//     snprintf(full, MAX_PATH, "%s/%s", path, entry->d_name);

//     if (stat(full, &st) == 0)
//       files[file_count].is_dir = S_ISDIR(st.st_mode);
//     else
//       files[file_count].is_dir = 0;

//     strncpy(files[file_count].name, entry->d_name, 255);
//     files[file_count].name[255] = '\0';

//     file_count++;
//   }

//   closedir(dir);

//   if (file_count > 1)
//     qsort(&files[1], file_count - 1, sizeof(FileItem), cmp_items);
// }

// /* ---------------- OPEN FILE ---------------- */
// void open_file(const char *path) {
//   if (fork() == 0) {
//     execlp("xdg-open", "xdg-open", path, NULL);
//     exit(0);
//   }
// }

// /* ---------------- COLORS ---------------- */
// void init_colors() {
//   start_color();
//   use_default_colors();

//   init_pair(1, COLOR_CYAN, -1);
//   init_pair(2, COLOR_WHITE, -1);
//   init_pair(3, COLOR_GREEN, -1);
//   init_pair(4, COLOR_MAGENTA, -1);
//   init_pair(5, COLOR_YELLOW, -1);
// }

// /* ---------------- WINDOWS ---------------- */
// void recreate_windows() {
//   if (left_win)
//     delwin(left_win);
//   if (right_win)
//     delwin(right_win);

//   int h, w;
//   getmaxyx(stdscr, h, w);

//   int safe_h = h - 1;
//   if (safe_h < 10)
//     safe_h = h;

//   int left_w = w * 70 / 100;
//   int right_w = w - left_w;

//   left_win = newwin(safe_h, left_w, 0, 0);
//   right_win = newwin(safe_h, right_w, 0, left_w);

//   clear();
//   refresh();
// }

// /* ---------------- DRAW LEFT ---------------- */
// void draw_left() {
//   werase(left_win);
//   box(left_win, 0, 0);

//   int h, w;
//   getmaxyx(left_win, h, w);

//   mvwprintw(left_win, 1, 2, "FILES: %s", current_path);

//   int max_visible = h - 4;

//   if (selected < offset)
//     offset = selected;

//   if (selected >= offset + max_visible)
//     offset = selected - max_visible + 1;

//   for (int i = 0; i < max_visible; i++) {
//     int idx = i + offset;
//     if (idx >= file_count)
//       break;

//     char *icon = "FILE";
//     int color = 2;

//     if (files[idx].is_dir) {
//       icon = " ";
//       color = 1;
//     } else if (is_music(files[idx].name)) {
//       icon = " ";
//       color = 3;
//     } else if (is_video(files[idx].name)) {
//       icon = " ";
//       color = 4;
//     } else if (is_image(files[idx].name)) {
//       icon = " ";
//       color = 5;
//     }

//     char shown[256];
//     trim_name(shown, files[idx].name, w - 10);

//     if (idx == selected)
//       wattron(left_win, A_REVERSE);

//     wattron(left_win, COLOR_PAIR(color));
//     mvwprintw(left_win, i + 3, 2, "%s %s", icon, shown);
//     wattroff(left_win, COLOR_PAIR(color));

//     if (idx == selected)
//       wattroff(left_win, A_REVERSE);
//   }

//   wrefresh(left_win);
// }

// /* ---------------- DRAW RIGHT ---------------- */
// void draw_right() {
//   werase(right_win);
//   box(right_win, 0, 0);

//   int h, w;
//   getmaxyx(right_win, h, w);

//   mvwprintw(right_win, 1, 2, "INFO PANEL");

//   char shortp[256];
//   trim_name(shortp, current_path, w - 5);
//   mvwprintw(right_win, 4, 2, "%s", shortp);

//   mvwprintw(right_win, 6, 2, "Files: %d", file_count);

//   if (file_count > 0) {
//     char short_name[256];
//     trim_name(short_name, files[selected].name, w - 5);
//     mvwprintw(right_win, 9, 2, "%s", short_name);
//   }

//   mvwprintw(right_win, h - 2, 2, "Ctrl+H Hidden: %s",
//             show_hidden ? "ON" : "OFF");

//   wrefresh(right_win);
// }

// /* ---------------- OPEN SELECTED ---------------- */
// void open_selected() {
//   char path[MAX_PATH];

//   if (!strcmp(files[selected].name, "..")) {
//     chdir("..");
//     getcwd(current_path, sizeof(current_path));
//     load_dir(current_path);
//     selected = 0;
//     offset = 0;
//     return;
//   }

//   join_path(path, current_path, files[selected].name);

//   if (files[selected].is_dir) {
//     if (chdir(path) == 0) {
//       getcwd(current_path, sizeof(current_path));
//       load_dir(current_path);
//       selected = 0;
//       offset = 0;
//     }
//   } else {
//     open_file(path);
//   }
// }

// /* ---------------- MAIN ---------------- */
// int main() {
//   initscr();
//   noecho();
//   cbreak();
//   keypad(stdscr, TRUE);
//   curs_set(0);

//   signal(SIGWINCH, handle_resize);

//   init_colors();

//   getcwd(current_path, sizeof(current_path));
//   load_dir(current_path);

//   recreate_windows();

//   while (1) {

//     if (resized) {
//       resized = 0;
//       endwin();
//       refresh();
//       recreate_windows();
//     }

//     draw_left();
//     draw_right();

//     int ch = getch();

//     switch (ch) {

//     case 'q':
//       endwin();
//       return 0;

//     case KEY_UP:
//       if (file_count > 0) {
//         selected--;
//         if (selected < 0)
//           selected = file_count - 1;
//       }
//       break;

//     case KEY_DOWN:
//       if (file_count > 0) {
//         selected++;
//         if (selected >= file_count)
//           selected = 0;
//       }
//       break;

//     case 10:
//       open_selected();
//       break;

//     case KEY_BACKSPACE:
//     case 127:
//       chdir("..");
//       getcwd(current_path, sizeof(current_path));
//       load_dir(current_path);
//       selected = 0;
//       offset = 0;
//       break;

//     case 8:
//       show_hidden = !show_hidden;
//       load_dir(current_path);
//       selected = 0;
//       offset = 0;
//       break;
//     }
//   }

//   endwin();
//   return 0;
// }
