// SPDX-License-Identifier: GPL-2.0+
/*
 * (C) Copyright 2011-2013 Pali Rohár <pali@kernel.org>
 */

#include <charset.h>
#include <ctype.h>
#include <cli.h>
#include <command.h>
#include <ansi.h>
#include <efi_config.h>
#include <efi_variable.h>
#include <dm.h>
#include <env.h>
#include <expo.h>
#include <log.h>
#include <menu.h>
#include <time.h>
#include <video.h>
#include <video_console.h>
#include <watchdog.h>
#include <malloc.h>
#include <linux/delay.h>
#include <linux/string.h>

/* maximum bootmenu entries */
#define MAX_COUNT	99

/* maximal size of bootmenu env
 *  9 = strlen("bootmenu_")
 *  2 = strlen(MAX_COUNT)
 *  1 = NULL term
 */
#define MAX_ENV_SIZE	(9 + 2 + 1)

enum bootmenu_ret {
	BOOTMENU_RET_SUCCESS = 0,
	BOOTMENU_RET_FAIL,
	BOOTMENU_RET_QUIT,
	BOOTMENU_RET_UPDATED,
};

enum boot_type {
	BOOTMENU_TYPE_NONE = 0,
	BOOTMENU_TYPE_BOOTMENU,
	BOOTMENU_TYPE_UEFI_BOOT_OPTION,
};

struct bootmenu_entry {
	unsigned short int num;		/* unique number 0 .. MAX_COUNT */
	char key[3];			/* key identifier of number */
	char *title;			/* title of entry */
	char *command;			/* hush command of entry */
	enum boot_type type;		/* boot type of entry */
	u16 bootorder;			/* order for each boot type */
	struct bootmenu_data *menu;	/* this bootmenu */
	struct bootmenu_entry *next;	/* next menu entry (num+1) */
};

static char *bootmenu_getoption(unsigned short int n)
{
	char name[MAX_ENV_SIZE];

	if (n > MAX_COUNT)
		return NULL;

	sprintf(name, "bootmenu_%d", n);
	return env_get(name);
}

static void bootmenu_print_entry(void *data)
{
	struct bootmenu_entry *entry = data;
	int reverse = (entry->menu->active == entry->num);

	/*
	 * Move cursor to line where the entry will be drown (entry->num)
	 * First 3 lines contain bootmenu header + 1 empty line
	 */
	printf(ANSI_CURSOR_POSITION, entry->num + 4, 7);

	if (reverse)
		puts(ANSI_COLOR_REVERSE);

	printf("%s", entry->title);

	if (reverse)
		puts(ANSI_COLOR_RESET);
}

static char *bootmenu_choice_entry(void *data)
{
	struct cli_ch_state s_cch, *cch = &s_cch;
	struct bootmenu_data *menu = data;
	struct bootmenu_entry *iter;
	enum bootmenu_key key = BKEY_NONE;
	int i;

	cli_ch_init(cch);

	while (1) {
		if (menu->delay >= 0) {
			/* Autoboot was not stopped */
			key = bootmenu_autoboot_loop(menu, cch);
		} else {
			/* Some key was pressed, so autoboot was stopped */
			key = bootmenu_loop(menu, cch);
		}

		switch (key) {
		case BKEY_UP:
			menu->last_active = menu->active;
			if (menu->active > 0)
				--menu->active;
			/* no menu key selected, regenerate menu */
			return NULL;
		case BKEY_DOWN:
			menu->last_active = menu->active;
			if (menu->active < menu->count - 1)
				++menu->active;
			/* no menu key selected, regenerate menu */
			return NULL;
		case BKEY_SHORTCUT:
			/* invalid shortcut, regenerate menu */
			if (cch->shortcut_key >= menu->count - 1)
				return NULL;
			/* shortcut_key value for Exit is is -1 */
			menu->active = cch->shortcut_key < 0 ? menu->count - 1 :
							       cch->shortcut_key;
			fallthrough;
		case BKEY_SELECT:
			iter = menu->first;
			for (i = 0; i < menu->active; ++i)
				iter = iter->next;
			return iter->key;
		case BKEY_QUIT:
			/* Quit by choosing the last entry */
			iter = menu->first;
			while (iter->next)
				iter = iter->next;
			return iter->key;
		default:
			break;
		}
	}

	/* never happens */
	debug("bootmenu: this should not happen");
	return NULL;
}

static bool bootmenu_need_reprint(void *data)
{
	struct bootmenu_data *menu = data;
	bool need_reprint;

	need_reprint = menu->last_active != menu->active;
	menu->last_active = menu->active;

	return need_reprint;
}

static void bootmenu_destroy(struct bootmenu_data *menu)
{
	struct bootmenu_entry *iter = menu->first;
	struct bootmenu_entry *next;

	while (iter) {
		next = iter->next;
		free(iter->title);
		free(iter->command);
		free(iter);
		iter = next;
	}
	free(menu);
}

static char bootmenu_entry_shortcut_key(int index)
{
	switch (index) {
	/* 1-9 shortcut key (0 reserved) */
	case 0 ... 8:
		return '1' + index;
	/* a-z shortcut key  */
	case 9 ... 34:
		return 'a' + index - 9;
	/* We support shortcut for up to 34 options (0 reserved) */
	default:
		return -ENOENT;
	}
}

/**
 * prepare_bootmenu_entry() - generate the bootmenu_xx entries
 *
 * This function read the "bootmenu_x" U-Boot environment variable
 * and generate the bootmenu entries.
 *
 * @menu:	pointer to the bootmenu structure
 * @current:	pointer to the last bootmenu entry list
 * @index:	pointer to the index of the last bootmenu entry,
 *		the number of bootmenu entry is added by this function
 * Return:	1 on success, negative value on error
 */
static int prepare_bootmenu_entry(struct bootmenu_data *menu,
				  struct bootmenu_entry **current,
				  unsigned short int *index)
{
	char *sep;
	const char *option;
	unsigned short int i = *index;
	struct bootmenu_entry *entry = NULL;
	struct bootmenu_entry *iter = *current;

	while ((option = bootmenu_getoption(i))) {
		char shortcut_key;
		int len;

		/* bootmenu_[num] format is "[title]=[commands]" */
		sep = strchr(option, '=');
		if (!sep) {
			printf("Invalid bootmenu entry: %s\n", option);
			break;
		}

		entry = malloc(sizeof(struct bootmenu_entry));
		if (!entry)
			return -ENOMEM;

		/* Add shotcut key option: %c. %s\0 */
		len = sep - option + 4;

		entry->title = malloc(len);
		if (!entry->title) {
			free(entry);
			return -ENOMEM;
		}

		shortcut_key = bootmenu_entry_shortcut_key(i);
		/* Use emtpy space if entry doesn't support shortcut key */
		snprintf(entry->title, len, "%c%c %s",
			 shortcut_key > 0 ? shortcut_key : ' ',
			 shortcut_key > 0 ? '.' : ' ',
			 option);

		entry->command = strdup(sep + 1);
		if (!entry->command) {
			free(entry->title);
			free(entry);
			return -ENOMEM;
		}

		sprintf(entry->key, "%d", i);

		entry->num = i;
		entry->menu = menu;
		entry->type = BOOTMENU_TYPE_BOOTMENU;
		entry->bootorder = i;
		entry->next = NULL;

		if (!iter)
			menu->first = entry;
		else
			iter->next = entry;

		iter = entry;
		++i;

		if (i == MAX_COUNT - 1)
			break;
	}

	*index = i;
	*current = iter;

	return 1;
}

#if (IS_ENABLED(CONFIG_CMD_BOOTEFI_BOOTMGR)) && (IS_ENABLED(CONFIG_CMD_EFICONFIG))
/**
 * prepare_uefi_bootorder_entry() - generate the uefi bootmenu entries
 *
 * This function reads the "BootOrder" UEFI variable
 * and generate the bootmenu entries in the order of "BootOrder".
 *
 * @menu:	pointer to the bootmenu structure
 * @current:	pointer to the last bootmenu entry list
 * @index:	pointer to the index of the last bootmenu entry,
 *		the number of uefi entry is added by this function
 * Return:	1 on success, negative value on error
 */
static int prepare_uefi_bootorder_entry(struct bootmenu_data *menu,
					struct bootmenu_entry **current,
					unsigned short int *index)
{
	u16 *bootorder;
	efi_status_t ret;
	unsigned short j;
	efi_uintn_t num, size;
	void *load_option;
	struct efi_load_option lo;
	u16 varname[] = u"Boot####";
	unsigned short int i = *index;
	struct bootmenu_entry *entry = NULL;
	struct bootmenu_entry *iter = *current;

	bootorder = efi_get_var(u"BootOrder", &efi_global_variable_guid, &size);
	if (!bootorder)
		return -ENOENT;

	num = size / sizeof(u16);
	for (j = 0; j < num; j++) {
		efi_create_indexed_name(varname, sizeof(varname),
					"Boot", bootorder[j]);
		load_option = efi_get_var(varname, &efi_global_variable_guid, &size);
		if (!load_option)
			continue;

		ret = efi_deserialize_load_option(&lo, load_option, &size);
		if (ret != EFI_SUCCESS) {
			log_warning("Invalid load option for %ls\n", varname);
			free(load_option);
			continue;
		}

		if (lo.attributes & LOAD_OPTION_ACTIVE) {
			char *buf;

			entry = malloc(sizeof(struct bootmenu_entry));
			if (!entry) {
				free(load_option);
				free(bootorder);
				return -ENOMEM;
			}
			buf = calloc(1, utf16_utf8_strlen(lo.label) + 1);
			if (!buf) {
				free(load_option);
				free(entry);
				free(bootorder);
				return -ENOMEM;
			}
			entry->title = buf;
			utf16_utf8_strncpy(&buf, lo.label, u16_strlen(lo.label));
			entry->command = strdup("bootefi bootmgr");
			sprintf(entry->key, "%d", i);
			entry->num = i;
			entry->menu = menu;
			entry->type = BOOTMENU_TYPE_UEFI_BOOT_OPTION;
			entry->bootorder = bootorder[j];
			entry->next = NULL;

			if (!iter)
				menu->first = entry;
			else
				iter->next = entry;

			iter = entry;
			i++;
		}

		free(load_option);

		if (i == MAX_COUNT - 1)
			break;
	}

	free(bootorder);
	*index = i;
	*current = iter;

	return 1;
}
#endif

/**
 * bootmenu_create() - create boot menu entries
 *
 * @uefi:	consider UEFI boot options
 * @delay:	autostart delay in seconds
 */
static struct bootmenu_data *bootmenu_create(int uefi, int delay)
{
	int ret;
	unsigned short int i = 0;
	struct bootmenu_data *menu;
	struct bootmenu_entry *iter = NULL;
	struct bootmenu_entry *entry;
	char *default_str;

	menu = malloc(sizeof(struct bootmenu_data));
	if (!menu)
		return NULL;

	menu->delay = delay;
	menu->active = 0;
	menu->last_active = -1;
	menu->first = NULL;

	default_str = env_get("bootmenu_default");
	if (default_str)
		menu->active = (int)simple_strtol(default_str, NULL, 10);

	ret = prepare_bootmenu_entry(menu, &iter, &i);
	if (ret < 0)
		goto cleanup;

#if (IS_ENABLED(CONFIG_CMD_BOOTEFI_BOOTMGR)) && (IS_ENABLED(CONFIG_CMD_EFICONFIG))
	if (uefi && i < MAX_COUNT - 1) {
		efi_status_t efi_ret;

		/*
		 * UEFI specification requires booting from removal media using
		 * a architecture-specific default image name such as BOOTAA64.EFI.
		 */
		efi_ret = efi_bootmgr_update_media_device_boot_option();
		if (efi_ret != EFI_SUCCESS)
			goto cleanup;

		ret = prepare_uefi_bootorder_entry(menu, &iter, &i);
		if (ret < 0 && ret != -ENOENT)
			goto cleanup;
	}
#endif

	/* Add Exit entry at the end */
	if (i <= MAX_COUNT - 1) {
		entry = malloc(sizeof(struct bootmenu_entry));
		if (!entry)
			goto cleanup;

		/* Add Quit entry if exiting bootmenu is disabled */
		if (!IS_ENABLED(CONFIG_BOOTMENU_DISABLE_UBOOT_CONSOLE))
			entry->title = strdup("0. Exit");
		else
			entry->title = strdup("0. Quit");

		if (!entry->title) {
			free(entry);
			goto cleanup;
		}

		entry->command = strdup("");
		if (!entry->command) {
			free(entry->title);
			free(entry);
			goto cleanup;
		}

		sprintf(entry->key, "%d", i);

		entry->num = i;
		entry->menu = menu;
		entry->type = BOOTMENU_TYPE_NONE;
		entry->next = NULL;

		if (!iter)
			menu->first = entry;
		else
			iter->next = entry;

		iter = entry;
		++i;
	}

	menu->count = i;

	if ((menu->active >= menu->count)||(menu->active < 0)) { //ensure active menuitem is inside menu
		printf("active menuitem (%d) is outside menu (0..%d)\n",menu->active,menu->count-1);
		menu->active=0;
	}

	return menu;

cleanup:
	bootmenu_destroy(menu);
	return NULL;
}

static void menu_display_statusline(struct menu *m)
{
	struct bootmenu_entry *entry;
	struct bootmenu_data *menu;

	if (menu_default_choice(m, (void *)&entry) < 0)
		return;

	menu = entry->menu;

	printf(ANSI_CURSOR_POSITION, 1, 1);
	puts(ANSI_CLEAR_LINE);
	printf(ANSI_CURSOR_POSITION, 2, 3);
	puts("*** U-Boot Boot Menu ***");
	puts(ANSI_CLEAR_LINE_TO_END);
	printf(ANSI_CURSOR_POSITION, 3, 1);
	puts(ANSI_CLEAR_LINE);

	/* First 3 lines are bootmenu header + 2 empty lines between entries */
	printf(ANSI_CURSOR_POSITION, menu->count + 5, 1);
	puts(ANSI_CLEAR_LINE);
	printf(ANSI_CURSOR_POSITION, menu->count + 6, 3);
	puts("Press UP/DOWN to move, ENTER to select, ESC to quit");
	puts(ANSI_CLEAR_LINE_TO_END);
	printf(ANSI_CURSOR_POSITION, menu->count + 7, 1);
	puts(ANSI_CLEAR_LINE);
}

static void handle_uefi_bootnext(void)
{
	u16 bootnext;
	efi_status_t ret;
	efi_uintn_t size;

	/* Initialize EFI drivers */
	ret = efi_init_obj_list();
	if (ret != EFI_SUCCESS)
		return;

	/* If UEFI BootNext variable is set, boot the BootNext load option */
	size = sizeof(u16);
	ret = efi_get_variable_int(u"BootNext",
				   &efi_global_variable_guid,
				   NULL, &size, &bootnext, NULL);
	if (ret == EFI_SUCCESS)
		/* BootNext does exist here, try to boot */
		run_command("bootefi bootmgr", 0);
}

#if CONFIG_IS_ENABLED(CMD_BOOTMENU_EXPO)
/**
 * struct bootmenu_expo - the boot menu drawn by expo on a display
 *
 * @exp: Expo holding the scene
 * @scn: The only scene
 * @menu_id: ID of the menu object
 * @countdown_id: ID of the text with the time left before autoboot
 * @item_ids: ID of the menu item of each entry
 * @countdown: Text of @countdown_id, updated in place
 */
struct bootmenu_expo {
	struct expo *exp;
	struct scene *scn;
	uint menu_id;
	uint countdown_id;
	uint *item_ids;
	char countdown[80];
};

/* Sizes are relative to the height of the display, as for a 1080p one */
#define BM_SCALE(ysize, px)	((ysize) * (px) / 1080)

/*
 * The countdown is measured and centred once, when the scene is set up:
 * menus grow if their size is worked out again. Keep it as wide as at the
 * start, with the seconds padded to as many digits as the delay has
 */
static void bootmenu_expo_countdown(struct bootmenu_data *menu,
				    struct bootmenu_expo *bm, int left)
{
	struct bootmenu_entry *iter;
	int i, digits;

	for (i = 0, iter = menu->first; i < menu->active; i++)
		iter = iter->next;
	for (digits = 1, i = menu->delay; i >= 10; i /= 10)
		digits++;

	snprintf(bm->countdown, sizeof(bm->countdown), "%s starts in %*d s",
		 iter->title + 3, digits, left);
}

static int bootmenu_expo_new(struct bootmenu_data *menu,
			     struct bootmenu_expo *bm)
{
	struct bootmenu_entry *iter;
	struct udevice *dev;
	struct scene *scn;
	struct expo *exp;
	int xsize, ysize, ret, id;
	const char *help;
	void *logo;

	ret = uclass_first_device_err(UCLASS_VIDEO, &dev);
	if (ret)
		return ret;
	xsize = video_get_xsize(dev);
	ysize = video_get_ysize(dev);

	ret = expo_new("bootmenu", NULL, &exp);
	if (ret)
		return log_msg_ret("exp", ret);
	bm->exp = exp;
	ret = expo_set_display(exp, dev);
	if (ret)
		return log_msg_ret("dis", ret);

	ret = scene_new(exp, "main", 0, &scn);
	if (ret < 0)
		return log_msg_ret("scn", ret);
	bm->scn = scn;

	exp->theme.font_size = BM_SCALE(ysize, 40);
	exp->theme.menu_inset = BM_SCALE(ysize, 12);
	exp->theme.menuitem_gap_y = BM_SCALE(ysize, 24);
	exp->show_highlight = true;

	id = scene_txt_str(scn, "title", 0, 0,
			   env_get("bootmenu_title") ?: "U-Boot Boot Menu",
			   NULL);
	ret = id < 0 ? id : 0;
	ret |= scene_txt_set_font(scn, id, NULL, BM_SCALE(ysize, 64));
	ret |= scene_obj_set_bbox(scn, id, 0, BM_SCALE(ysize, 80),
				  SCENEOB_DISPLAY_MAX, BM_SCALE(ysize, 160));
	ret |= scene_obj_set_halign(scn, id, SCENEOA_CENTRE);

	logo = video_get_u_boot_logo();
	if (logo) {
		id = scene_img(scn, "logo", 0, logo, NULL);
		ret |= id < 0 ? id : 0;
		ret |= scene_obj_set_pos(scn, id, xsize - BM_SCALE(ysize, 260),
					 BM_SCALE(ysize, 60));
	}

	id = scene_menu(scn, "menu", 0, NULL);
	ret |= id < 0 ? id : 0;
	bm->menu_id = id;
	ret |= scene_obj_set_pos(scn, id, xsize / 4, BM_SCALE(ysize, 240));

	bm->item_ids = calloc(menu->count, sizeof(*bm->item_ids));
	if (!bm->item_ids)
		return log_msg_ret("ids", -ENOMEM);
	for (iter = menu->first; iter && !ret; iter = iter->next) {
		uint label;

		label = scene_txt_str(scn, "label", 0, 0, iter->title, NULL);
		id = scene_menuitem(scn, bm->menu_id, "item", 0, 0, label, 0,
				    0, 0, NULL);
		ret |= id < 0 ? id : 0;
		bm->item_ids[iter->num] = id;
	}

	help = env_get("bootmenu_help") ?:
		"Press UP/DOWN to move, ENTER to select, ESC to quit";
	id = scene_txt_str(scn, "help", 0, 0, help, NULL);
	ret |= id < 0 ? id : 0;
	ret |= scene_txt_set_font(scn, id, NULL, BM_SCALE(ysize, 32));
	ret |= scene_obj_set_bbox(scn, id, 0, ysize - BM_SCALE(ysize, 200),
				  SCENEOB_DISPLAY_MAX,
				  ysize - BM_SCALE(ysize, 150));
	ret |= scene_obj_set_halign(scn, id, SCENEOA_CENTRE);

	if (menu->delay >= 0)
		bootmenu_expo_countdown(menu, bm, menu->delay);
	id = scene_txt_str(scn, "countdown", 0, 0, bm->countdown, NULL);
	ret |= id < 0 ? id : 0;
	bm->countdown_id = id;
	ret |= scene_txt_set_font(scn, id, NULL, BM_SCALE(ysize, 32));
	ret |= scene_obj_set_bbox(scn, id, 0, ysize - BM_SCALE(ysize, 130),
				  SCENEOB_DISPLAY_MAX,
				  ysize - BM_SCALE(ysize, 80));
	ret |= scene_obj_set_halign(scn, id, SCENEOA_CENTRE);
	if (ret)
		return log_msg_ret("obj", -EINVAL);

	ret = expo_set_scene_id(exp, scn->id);
	if (ret)
		return log_msg_ret("sid", ret);
	ret = expo_calc_dims(exp);
	if (ret)
		return log_msg_ret("dim", ret);
	scene_set_highlight_id(scn, bm->menu_id);

	return 0;
}

static int bootmenu_expo_update(struct bootmenu_data *menu,
				struct bootmenu_expo *bm, int left)
{
	int ret;

	/* Only shown until a key is pressed, so the entry does not change */
	if (left >= 0)
		bootmenu_expo_countdown(menu, bm, left);
	scene_obj_set_hide(bm->scn, bm->countdown_id, left < 0);

	ret = scene_menu_select_item(bm->scn, bm->menu_id,
				     bm->item_ids[menu->active]);
	if (ret)
		return log_msg_ret("sel", ret);
	ret = scene_arrange(bm->scn);
	if (ret)
		return log_msg_ret("arr", ret);

	return expo_render(bm->exp);
}

/**
 * bootmenu_expo_choose() - let the user pick an entry on a display
 *
 * Draws the menu with expo and waits for the keys, as bootmenu_choice_entry()
 * does for the text menu, counting down to the default entry until a key is
 * pressed
 *
 * @menu: Boot menu
 * Return: entry chosen (the last one to quit), or NULL if the menu cannot be
 * drawn
 */
static struct bootmenu_entry *bootmenu_expo_choose(struct bootmenu_data *menu)
{
	struct bootmenu_expo bm = { };
	struct cli_ch_state s_cch, *cch = &s_cch;
	struct bootmenu_entry *iter;
	struct udevice *cons;
	ulong start = get_timer(0);
	int left = menu->delay, shown = -2;
	bool redraw = true, idle = false;
	int i, ret;

	ret = bootmenu_expo_new(menu, &bm);
	if (ret) {
		log_err("Cannot draw the boot menu (err=%dE)\n", ret);
		if (bm.exp)
			expo_destroy(bm.exp);
		free(bm.item_ids);
		return NULL;
	}
	cons = bm.exp->cons;

	cli_ch_init(cch);
	for (;;) {
		enum bootmenu_key key = BKEY_NONE;
		int c;

		if (left >= 0) {
			left = menu->delay - get_timer(start) / 1000;
			if (left <= 0) {
				key = BKEY_SELECT;
				left = 0;
			}
		}
		if (redraw || left != shown) {
			ret = bootmenu_expo_update(menu, &bm, left);
			if (ret)
				log_debug("bootmenu: render (err=%dE)\n", ret);
			redraw = false;
			shown = left;
		}

		if (key == BKEY_NONE) {
			c = cli_ch_process(cch, 0);
			if (!c && tstc()) {
				c = cli_ch_process(cch, getchar());
				idle = false;
			} else if (!c) {
				schedule();
				mdelay(10);
				/*
				 * An escape with nothing after it for a while
				 * is the escape key, not the start of an arrow
				 */
				c = cli_ch_process(cch, idle ? -ETIMEDOUT : 0);
				idle = true;
			}
			if (!c)
				continue;

			/* Any key stops the countdown */
			if (left >= 0) {
				left = -1;
				redraw = true;
			}
			key = bootmenu_conv_key(c);
			if (key == BKEY_NONE && isalnum(c)) {
				i = bootmenu_conv_shortcut_key(menu, c);
				if (i < -1 || i >= menu->count - 1)
					continue;
				menu->active = i < 0 ? menu->count - 1 : i;
				key = BKEY_SELECT;
			}
		}

		if (key == BKEY_UP && menu->active > 0) {
			menu->active--;
			redraw = true;
		} else if (key == BKEY_DOWN && menu->active < menu->count - 1) {
			menu->active++;
			redraw = true;
		} else if (key == BKEY_QUIT) {
			menu->active = menu->count - 1;
			break;
		} else if (key == BKEY_SELECT) {
			break;
		}
	}

	expo_destroy(bm.exp);
	free(bm.item_ids);
	/* Back to the default font of the console */
	vidconsole_select_font(cons, NULL, 0);

	for (i = 0, iter = menu->first; i < menu->active; i++)
		iter = iter->next;

	return iter;
}

static bool bootmenu_use_expo(void)
{
	struct udevice *dev;

	if (env_get_yesno("bootmenu_text") == 1)
		return false;

	return !uclass_first_device_err(UCLASS_VIDEO, &dev);
}
#else
static struct bootmenu_entry *bootmenu_expo_choose(struct bootmenu_data *menu)
{
	return NULL;
}

static bool bootmenu_use_expo(void)
{
	return false;
}
#endif

/**
 * bootmenu_show - display boot menu
 *
 * @uefi:	generated entries for UEFI boot options
 * @delay:	autoboot delay in seconds
 */
static enum bootmenu_ret bootmenu_show(int uefi, int delay)
{
	int cmd_ret = CMD_RET_SUCCESS;
	int init = 0;
	void *choice = NULL;
	char *title = NULL;
	char *command = NULL;
	struct menu *menu;
	struct bootmenu_entry *iter;
	int ret = BOOTMENU_RET_SUCCESS;
	struct bootmenu_data *bootmenu;
	efi_status_t efi_ret = EFI_SUCCESS;
	char *option, *sep;

	if (IS_ENABLED(CONFIG_CMD_BOOTEFI_BOOTMGR) && uefi)
		handle_uefi_bootnext();

	/* If delay is 0 do not create menu, just run first entry */
	if (delay == 0) {
		option = bootmenu_getoption(0);
		if (!option) {
			puts("bootmenu option 0 was not found\n");
			return BOOTMENU_RET_FAIL;
		}
		sep = strchr(option, '=');
		if (!sep) {
			puts("bootmenu option 0 is invalid\n");
			return BOOTMENU_RET_FAIL;
		}
		cmd_ret = run_command(sep + 1, 0);
		return (cmd_ret == CMD_RET_SUCCESS ? BOOTMENU_RET_SUCCESS : BOOTMENU_RET_FAIL);
	}

	bootmenu = bootmenu_create(uefi, delay);
	if (!bootmenu)
		return BOOTMENU_RET_FAIL;

	if (bootmenu_use_expo()) {
		menu = NULL;
		iter = bootmenu_expo_choose(bootmenu);
		if (iter) {
			init = 1;
			title = strdup(iter->title);
			command = strdup(iter->command);
			if (iter->num == iter->menu->count - 1) {
				ret = BOOTMENU_RET_QUIT;
				goto cleanup;
			}
			goto chosen;
		}
		/* No display after all: fall back to the text menu */
	}

	menu = menu_create(NULL, bootmenu->delay, 1, menu_display_statusline,
			   bootmenu_print_entry, bootmenu_choice_entry,
			   bootmenu_need_reprint, bootmenu);
	if (!menu) {
		bootmenu_destroy(bootmenu);
		return BOOTMENU_RET_FAIL;
	}

	for (iter = bootmenu->first; iter; iter = iter->next) {
		if (menu_item_add(menu, iter->key, iter) != 1)
			goto cleanup;
	}

	/* Default menu entry is always first */
	menu_default_set(menu, "0");

	puts(ANSI_CURSOR_HIDE);
	puts(ANSI_CLEAR_CONSOLE);
	printf(ANSI_CURSOR_POSITION, 1, 1);

	init = 1;

	if (menu_get_choice(menu, &choice) == 1) {
		iter = choice;
		title = strdup(iter->title);
		command = strdup(iter->command);

		/* last entry exits bootmenu */
		if (iter->num == iter->menu->count - 1) {
			ret = BOOTMENU_RET_QUIT;
			goto cleanup;
		}
	} else {
		goto cleanup;
	}

chosen:
	/*
	 * If the selected entry is UEFI BOOT####, set the BootNext variable.
	 * Then uefi bootmgr is invoked by the preset command in iter->command.
	 */
	if (IS_ENABLED(CONFIG_CMD_BOOTEFI_BOOTMGR)) {
		if (iter->type == BOOTMENU_TYPE_UEFI_BOOT_OPTION) {
			/*
			 * UEFI specification requires BootNext variable needs non-volatile
			 * attribute, but this BootNext is only used inside of U-Boot and
			 * removed by efi bootmgr once BootNext is processed.
			 * So this BootNext can be volatile.
			 */
			efi_ret = efi_set_variable_int(u"BootNext", &efi_global_variable_guid,
						       EFI_VARIABLE_BOOTSERVICE_ACCESS |
						       EFI_VARIABLE_RUNTIME_ACCESS,
						       sizeof(u16), &iter->bootorder, false);
			if (efi_ret != EFI_SUCCESS)
				goto cleanup;
		}
	}

cleanup:
	if (menu)
		menu_destroy(menu);
	bootmenu_destroy(bootmenu);

	if (init) {
		puts(ANSI_CURSOR_SHOW);
		puts(ANSI_CLEAR_CONSOLE);
		printf(ANSI_CURSOR_POSITION, 1, 1);
	}

	if (title && command && *command) {
		debug("Starting entry '%s'\n", title);
		free(title);
		if (efi_ret == EFI_SUCCESS)
			cmd_ret = run_command(command, 0);
		free(command);
	}

#ifdef CFG_POSTBOOTMENU
	run_command(CFG_POSTBOOTMENU, 0);
#endif

	if (efi_ret != EFI_SUCCESS || cmd_ret != CMD_RET_SUCCESS)
		ret = BOOTMENU_RET_FAIL;

	return ret;
}

#ifdef CONFIG_AUTOBOOT_MENU_SHOW
int menu_show(int bootdelay)
{
	int ret;

	while (1) {
		ret = bootmenu_show(1, bootdelay);
		bootdelay = -1;
		if (ret == BOOTMENU_RET_UPDATED)
			continue;

		if (IS_ENABLED(CONFIG_BOOTMENU_DISABLE_UBOOT_CONSOLE)) {
			if (ret == BOOTMENU_RET_QUIT) {
				/* default boot process */
				if (IS_ENABLED(CONFIG_CMD_BOOTEFI_BOOTMGR))
					run_command("bootefi bootmgr", 0);

				run_command("run bootcmd", 0);
			}
		} else {
			break;
		}
	}

	return -1; /* -1 - abort boot and run monitor code */
}
#endif

int do_bootmenu(struct cmd_tbl *cmdtp, int flag, int argc, char *const argv[])
{
	char *delay_str = NULL;
	int delay = 10;
	int uefi = 0;

#if defined(CONFIG_BOOTDELAY) && (CONFIG_BOOTDELAY >= 0)
	delay = CONFIG_BOOTDELAY;
#endif

	if (argc >= 2) {
		if (!strcmp("-e", argv[1])) {
			uefi = 1;
			--argc;
			++argv;
		}
	}
	if (argc >= 2)
		delay_str = argv[1];

	if (!delay_str)
		delay_str = env_get("bootmenu_delay");

	if (delay_str)
		delay = (int)simple_strtol(delay_str, NULL, 10);

	bootmenu_show(uefi, delay);
	return 0;
}

U_BOOT_CMD(
	bootmenu, 2, 1, do_bootmenu,
	"ANSI terminal bootmenu",
	"[-e] [delay]\n"
	"-e    - show UEFI entries\n"
	"delay - show ANSI terminal bootmenu with autoboot delay"
);
