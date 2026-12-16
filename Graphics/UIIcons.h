#pragma once

// UI icons: Lucide SVGs (Resources/Icons, ISC licence) rasterised by DebugUI into the UI fonts.
// Each icon is a private-use codepoint, so it can be concatenated into any label: ICON_PLUS " Create".
// To add one: copy its SVG into Resources/Icons, then append it to the end of both lists below.

#define UI_ICON_FIRST_CODEPOINT 0xE000

#define ICON_PLUS           "\xee\x80\x80"
#define ICON_MINUS          "\xee\x80\x81"
#define ICON_X              "\xee\x80\x82"
#define ICON_CHECK          "\xee\x80\x83"
#define ICON_CHEVRON_DOWN   "\xee\x80\x84"
#define ICON_CHEVRON_RIGHT  "\xee\x80\x85"
#define ICON_CHEVRON_LEFT   "\xee\x80\x86"
#define ICON_CHEVRON_UP     "\xee\x80\x87"
#define ICON_ARROW_UP       "\xee\x80\x88"
#define ICON_ELLIPSIS       "\xee\x80\x89"
#define ICON_SEARCH         "\xee\x80\x8a"
#define ICON_FUNNEL         "\xee\x80\x8b"
#define ICON_FOLDER         "\xee\x80\x8c"
#define ICON_FOLDER_OPEN    "\xee\x80\x8d"
#define ICON_FOLDER_PLUS    "\xee\x80\x8e"
#define ICON_FILE           "\xee\x80\x8f"
#define ICON_FILE_IMAGE     "\xee\x80\x90"
#define ICON_FILE_TEXT      "\xee\x80\x91"
#define ICON_FILE_CODE      "\xee\x80\x92"
#define ICON_IMPORT         "\xee\x80\x93"
#define ICON_SAVE           "\xee\x80\x94"
#define ICON_TRASH          "\xee\x80\x95"
#define ICON_COPY           "\xee\x80\x96"
#define ICON_CUT            "\xee\x80\x97"
#define ICON_PASTE          "\xee\x80\x98"
#define ICON_UNDO           "\xee\x80\x99"
#define ICON_REDO           "\xee\x80\x9a"
#define ICON_REFRESH        "\xee\x80\x9b"
#define ICON_EXTERNAL       "\xee\x80\x9c"
#define ICON_LINK           "\xee\x80\x9d"
#define ICON_PEN            "\xee\x80\x9e"
#define ICON_EYE            "\xee\x80\x9f"
#define ICON_EYE_OFF        "\xee\x80\xa0"
#define ICON_LOCK           "\xee\x80\xa1"
#define ICON_UNLOCK         "\xee\x80\xa2"
#define ICON_SETTINGS       "\xee\x80\xa3"
#define ICON_SLIDERS        "\xee\x80\xa4"
#define ICON_KEYBOARD       "\xee\x80\xa5"
#define ICON_BOOK           "\xee\x80\xa6"
#define ICON_HELP           "\xee\x80\xa7"
#define ICON_INFO           "\xee\x80\xa8"
#define ICON_WARNING        "\xee\x80\xa9"
#define ICON_ERROR          "\xee\x80\xaa"
#define ICON_SKULL          "\xee\x80\xab"
#define ICON_CIRCLE_CHECK   "\xee\x80\xac"
#define ICON_PLAY           "\xee\x80\xad"
#define ICON_PAUSE          "\xee\x80\xae"
#define ICON_STEP_FORWARD   "\xee\x80\xaf"
#define ICON_STEP_BACK      "\xee\x80\xb0"
#define ICON_FAST_FORWARD   "\xee\x80\xb1"
#define ICON_REWIND         "\xee\x80\xb2"
#define ICON_SKIP_BACK      "\xee\x80\xb3"
#define ICON_MOVE           "\xee\x80\xb4"
#define ICON_ROTATE         "\xee\x80\xb5"
#define ICON_SCALE          "\xee\x80\xb6"
#define ICON_BOUNDS         "\xee\x80\xb7"
#define ICON_MAGNET         "\xee\x80\xb8"
#define ICON_GLOBE          "\xee\x80\xb9"
#define ICON_CROSSHAIR      "\xee\x80\xba"
#define ICON_FOCUS          "\xee\x80\xbb"
#define ICON_MAXIMIZE       "\xee\x80\xbc"
#define ICON_ZOOM_IN        "\xee\x80\xbd"
#define ICON_ZOOM_OUT       "\xee\x80\xbe"
#define ICON_CAMERA         "\xee\x80\xbf"
#define ICON_VIDEO          "\xee\x81\x80"
#define ICON_POINTER        "\xee\x81\x81"
#define ICON_GAUGE          "\xee\x81\x82"
#define ICON_MEMORY         "\xee\x81\x83"
#define ICON_CPU            "\xee\x81\x84"
#define ICON_MAP            "\xee\x81\x85"
#define ICON_SUN            "\xee\x81\x86"
#define ICON_LIGHTBULB      "\xee\x81\x87"
#define ICON_LAMP           "\xee\x81\x88"
#define ICON_WAND           "\xee\x81\x89"
#define ICON_FLAME          "\xee\x81\x8a"
#define ICON_BUG            "\xee\x81\x8b"
#define ICON_LAYERS         "\xee\x81\x8c"
#define ICON_BOX            "\xee\x81\x8d"
#define ICON_BOXES          "\xee\x81\x8e"
#define ICON_BLOCKS         "\xee\x81\x8f"
#define ICON_SHAPES         "\xee\x81\x90"
#define ICON_SQUARE         "\xee\x81\x91"
#define ICON_CIRCLE         "\xee\x81\x92"
#define ICON_CIRCLE_DOT     "\xee\x81\x93"
#define ICON_SPARKLES       "\xee\x81\x94"
#define ICON_STICKER        "\xee\x81\x95"
#define ICON_SCAN           "\xee\x81\x96"
#define ICON_GRID           "\xee\x81\x97"
#define ICON_GRID_3         "\xee\x81\x98"
#define ICON_LAYOUT         "\xee\x81\x99"
#define ICON_PALETTE        "\xee\x81\x9a"
#define ICON_IMAGE          "\xee\x81\x9b"
#define ICON_FILM           "\xee\x81\x9c"
#define ICON_BONE           "\xee\x81\x9d"
#define ICON_VOLUME         "\xee\x81\x9e"
#define ICON_MUSIC          "\xee\x81\x9f"
#define ICON_LANGUAGES      "\xee\x81\xa0"
#define ICON_TYPE           "\xee\x81\xa1"
#define ICON_HASH           "\xee\x81\xa2"
#define ICON_LIST           "\xee\x81\xa3"
#define ICON_LIST_TREE      "\xee\x81\xa4"
#define ICON_CLIPBOARD_LIST "\xee\x81\xa5"
#define ICON_TAG            "\xee\x81\xa6"
#define ICON_BRACES         "\xee\x81\xa7"
#define ICON_CODE           "\xee\x81\xa8"
#define ICON_GIT_BRANCH     "\xee\x81\xa9"
#define ICON_NETWORK        "\xee\x81\xaa"
#define ICON_WORKFLOW       "\xee\x81\xab"
#define ICON_COMPONENT      "\xee\x81\xac"
#define ICON_TERMINAL       "\xee\x81\xad"
#define ICON_ZAP            "\xee\x81\xae"
#define ICON_GAMEPAD        "\xee\x81\xaf"
#define ICON_MOUSE          "\xee\x81\xb0"
#define ICON_VIBRATE        "\xee\x81\xb1"
#define ICON_WHEEL          "\xee\x81\xb2"

namespace Columbus::UIIcons
{

	// SVG file names in codepoint order, starting at UI_ICON_FIRST_CODEPOINT.
	inline constexpr const char* Files[] =
	{
		"plus",
		"minus",
		"x",
		"check",
		"chevron-down",
		"chevron-right",
		"chevron-left",
		"chevron-up",
		"arrow-up",
		"ellipsis",
		"search",
		"funnel",
		"folder",
		"folder-open",
		"folder-plus",
		"file",
		"file-image",
		"file-text",
		"file-code",
		"file-input",
		"save",
		"trash",
		"copy",
		"scissors",
		"clipboard-paste",
		"undo-2",
		"redo-2",
		"refresh-cw",
		"external-link",
		"link",
		"pen",
		"eye",
		"eye-off",
		"lock",
		"lock-open",
		"settings",
		"sliders-horizontal",
		"keyboard",
		"book-open",
		"circle-question-mark",
		"info",
		"triangle-exclamation-point",
		"circle-x",
		"skull",
		"circle-check",
		"play",
		"pause",
		"step-forward",
		"step-back",
		"fast-forward",
		"rewind",
		"skip-back",
		"move",
		"rotate-cw",
		"scaling",
		"square-dashed",
		"magnet",
		"globe",
		"crosshair",
		"focus",
		"maximize",
		"zoom-in",
		"zoom-out",
		"camera",
		"video",
		"mouse-pointer-2",
		"gauge",
		"memory-stick",
		"cpu",
		"map",
		"sun",
		"lightbulb",
		"lamp-ceiling",
		"wand-sparkles",
		"flame",
		"bug",
		"layers",
		"box",
		"boxes",
		"blocks",
		"shapes",
		"square",
		"circle",
		"circle-dot",
		"sparkles",
		"sticker",
		"scan",
		"layout-grid",
		"grid-3x3",
		"layout-dashboard",
		"palette",
		"image",
		"film",
		"bone",
		"volume-2",
		"eighth-notes",
		"languages",
		"type",
		"hash",
		"list",
		"list-tree",
		"clipboard-list",
		"tag",
		"braces",
		"code",
		"git-branch",
		"network",
		"workflow",
		"component",
		"terminal",
		"zap",
		"gamepad-2",
		"mouse",
		"vibrate",
		"steering-wheel",
	};

}
