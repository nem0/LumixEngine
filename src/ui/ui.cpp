#include "core/log.h"
#include "core/math.h"
#include "core/os.h"
#include "core/profiler.h"
#include "core/stack_array.h"
#include "core/string.h"
#include "renderer/sprite.h"
#include "renderer/draw2d.h"
#include "renderer/font.h"
#include "renderer/texture.h"
#include "ui.h"
#include "ui_tokenizer.h"

namespace Lumix::ui {

static const char* tokenTypeToString(UITokenizer::Token::Type type) {
	switch (type) {
		case UITokenizer::Token::UNDEFINED: return "UNDEFINED";
		case UITokenizer::Token::EOF: return "EOF";
		case UITokenizer::Token::ERROR: return "ERROR";
		case UITokenizer::Token::IDENTIFIER: return "IDENTIFIER";
		case UITokenizer::Token::STRING: return "STRING";
		case UITokenizer::Token::NUMBER: return "NUMBER";
		case UITokenizer::Token::PERCENTAGE: return "PERCENTAGE";
		case UITokenizer::Token::EM: return "EM";
		case UITokenizer::Token::EQUALS: return "EQUALS";
		case UITokenizer::Token::LBRACE: return "LBRACE";
		case UITokenizer::Token::RBRACE: return "RBRACE";
		case UITokenizer::Token::COLON: return "COLON";
		case UITokenizer::Token::SEMICOLON: return "SEMICOLON";
		case UITokenizer::Token::DOT: return "DOT";
		case UITokenizer::Token::COLOR: return "COLOR";
		case UITokenizer::Token::DOLLAR: return "DOLLAR";
		case UITokenizer::Token::LBRACKET: return "LBRACKET";
		case UITokenizer::Token::RBRACKET: return "RBRACKET";
		case UITokenizer::Token::TEXT: return "TEXT";
	}
	return "UNKNOWN";
}

static bool isInlineTag(Tag tag) {
	return tag == Tag::SPAN || tag == Tag::IMAGE || tag == Tag::BR;
}

Tag parseTag(StringView str) {
	const u32 len = (u32)str.size();
	if (len == 0) return Tag::INVALID;
	const char* s = str.data;

	switch (len) {
		case 2: if (memcmp(s, "br", 2) == 0) return Tag::BR; break;
		case 3: if (memcmp(s, "box", 3) == 0) return Tag::BOX; break;
		case 4: if (memcmp(s, "span", 4) == 0) return Tag::SPAN; break;
		case 5:
			if (memcmp(s, "image", 5) == 0) return Tag::IMAGE;
			if (memcmp(s, "input", 5) == 0) return Tag::INPUT;
			break;
		case 6: if (memcmp(s, "canvas", 6) == 0) return Tag::CANVAS; break;
	}
	return Tag::INVALID;
}

AttributeName parseAttributeName(StringView str) {
	const u32 len = (u32)str.size();
	if (len == 0) return AttributeName::INVALID;
	const char* s = str.data;

	switch (s[0]) {
		case 'a':
			if (len == 5 && memcmp(s, "align", 5) == 0) return AttributeName::ALIGN;
			if (len == 11 && memcmp(s, "align-items", 11) == 0) return AttributeName::ALIGN_ITEMS;
			break;
		case 'b':
			if (len == 6 && memcmp(s, "bg-fit", 6) == 0) return AttributeName::BG_FIT;
			if (len == 8) {
				if (memcmp(s, "bg-color", 8) == 0) return AttributeName::BG_COLOR;
				if (memcmp(s, "bg-image", 8) == 0) return AttributeName::BG_IMAGE;
			}
			break;
		case 'c':
			if (len == 5) {
				if (memcmp(s, "class", 5) == 0) return AttributeName::CLASS;
				if (memcmp(s, "color", 5) == 0) return AttributeName::COLOR;
			}
			if (len == 8 && memcmp(s, "clipping", 8) == 0) return AttributeName::CLIPPING;
			break;
		case 'd': if (len == 9 && memcmp(s, "direction", 9) == 0) return AttributeName::DIRECTION; break;
		case 'f':
			if (len == 3 && memcmp(s, "fit", 3) == 0) return AttributeName::FIT;
			if (len == 4 && memcmp(s, "font", 4) == 0) return AttributeName::FONT;
			if (len == 9 && memcmp(s, "font-size", 9) == 0) return AttributeName::FONT_SIZE;
			if (len == 10 && memcmp(s, "font-scale", 10) == 0) return AttributeName::FONT_SCALE;
			break;
		case 'g': if (len == 4 && memcmp(s, "grow", 4) == 0) return AttributeName::GROW; break;
		case 'h': if (len == 6 && memcmp(s, "height", 6) == 0) return AttributeName::HEIGHT; break;
		case 'i': if (len == 2 && memcmp(s, "id", 2) == 0) return AttributeName::ID; break;
		case 'j': if (len == 15 && memcmp(s, "justify-content", 15) == 0) return AttributeName::JUSTIFY_CONTENT; break;
		case 'l': if (len == 4 && memcmp(s, "left", 4) == 0) return AttributeName::LEFT; break;
		case 'm':
			if (len == 6 && memcmp(s, "margin", 6) == 0) return AttributeName::MARGIN;
			if (len == 11 && memcmp(s, "margin-left", 11) == 0) return AttributeName::MARGIN_LEFT;
			if (len == 12 && memcmp(s, "margin-right", 12) == 0) return AttributeName::MARGIN_RIGHT;
			if (len == 10 && memcmp(s, "margin-top", 10) == 0) return AttributeName::MARGIN_TOP;
			if (len == 13 && memcmp(s, "margin-bottom", 13) == 0) return AttributeName::MARGIN_BOTTOM;
			break;
		case 'o':
			if (len == 7 && memcmp(s, "opacity", 7) == 0) return AttributeName::OPACITY;
			if (len == 8 && memcmp(s, "on-click", 8) == 0) return AttributeName::ON_CLICK;
			break;
		case 'p':
			if (len == 7 && memcmp(s, "pivot-x", 7) == 0) return AttributeName::PIVOT_X;
			if (len == 7 && memcmp(s, "pivot-y", 7) == 0) return AttributeName::PIVOT_Y;
			if (len == 7 && memcmp(s, "padding", 7) == 0) return AttributeName::PADDING;
			if (len == 8 && memcmp(s, "position", 8) == 0) return AttributeName::POSITION;
			if (len == 12 && memcmp(s, "padding-left", 12) == 0) return AttributeName::PADDING_LEFT;
			if (len == 13 && memcmp(s, "padding-right", 13) == 0) return AttributeName::PADDING_RIGHT;
			if (len == 14 && memcmp(s, "padding-bottom", 14) == 0) return AttributeName::PADDING_BOTTOM;
			if (len == 11) {
				if (memcmp(s, "padding-top", 11) == 0) return AttributeName::PADDING_TOP;
				if (memcmp(s, "placeholder", 11) == 0) return AttributeName::PLACEHOLDER;
			}
			break;
		case 's': if (len == 3 && memcmp(s, "src", 3) == 0) return AttributeName::SRC; break;
		case 't':
			if (len == 4 && memcmp(s, "text", 4) == 0) return AttributeName::TEXT;
			if (len == 3 && memcmp(s, "top", 3) == 0) return AttributeName::TOP;
			break;
		case 'v': if (len == 7 && memcmp(s, "visible", 7) == 0) return AttributeName::VISIBLE; break;
		case 'w':
			if (len == 5 && memcmp(s, "width", 5) == 0) return AttributeName::WIDTH;
			if (len == 4 && memcmp(s, "wrap", 4) == 0) return AttributeName::WRAP;
			break;
	}

	return AttributeName::INVALID;
}

static bool hasClassId(Span<InternString> ids, InternString id) {
	for (InternString i : ids) if (i == id) return true;
	return false;
}

static int sourcePriority(AttributeSource source) {
	return source == AttributeSource::ELEMENT ? 2 : 1;
}

static bool parseBool(StringView value, bool& out) {
	if (value == "true") {
		out = true;
		return true;
	}
	if (value == "false") {
		out = false;
		return true;
	}
	return false;
}

static bool parseColor(StringView str, Color& out) {
	if ((str.size() != 7 && str.size() != 9) || str[0] != '#') return false;
	auto hexToInt = [](const char* s, int len) -> int {
		int res = 0;
		for (int i = 0; i < len; ++i) {
			char c = s[i];
			int d = 0;
			if (c >= '0' && c <= '9') d = c - '0';
			else if (c >= 'a' && c <= 'f') d = 10 + (c - 'a');
			else if (c >= 'A' && c <= 'F') d = 10 + (c - 'A');
			else return -1;
			res = res * 16 + d;
		}
		return res;
	};
	int r = hexToInt(str.data + 1, 2);
	int g = hexToInt(str.data + 3, 2);
	int b = hexToInt(str.data + 5, 2);
	int a = str.size() == 9 ? hexToInt(str.data + 7, 2) : 255;
	if (r < 0 || g < 0 || b < 0 || a < 0) return false;
	out = Color(u8(r), u8(g), u8(b), u8(a));
	return true;
}

static bool parseOpacity(StringView value, float& out) {
	float opacity = 0.0f;
	const char* end = fromCString(value, opacity);
	if (!end) return false;

	if (end == value.end() - 1 && *end == '%') {
		opacity *= 0.01f;
	}
	else if (end != value.end()) {
		return false;
	}

	out = clamp(opacity, 0.f, 1.f);
	return true;
}

const char* attributeNameToString(AttributeName name) {
	switch (name) {
		case AttributeName::ID: return "id";
		case AttributeName::CLASS: return "class";
		case AttributeName::FONT_SIZE: return "font-size";
		case AttributeName::FONT_SCALE: return "font-scale";
		case AttributeName::FONT: return "font";
		case AttributeName::WIDTH: return "width";
		case AttributeName::HEIGHT: return "height";
		case AttributeName::TOP: return "top";
		case AttributeName::LEFT: return "left";
		case AttributeName::PIVOT_X: return "pivot-x";
		case AttributeName::PIVOT_Y: return "pivot-y";
		case AttributeName::POSITION: return "position";
		case AttributeName::MARGIN: return "margin";
		case AttributeName::PADDING: return "padding";
		case AttributeName::BG_IMAGE: return "background-image";
		case AttributeName::BG_FIT: return "background-fit";
		case AttributeName::ALIGN: return "align";
		case AttributeName::ALIGN_ITEMS: return "align-items";
		case AttributeName::BG_COLOR: return "bg-color";
		case AttributeName::CLIPPING: return "clipping";
		case AttributeName::COLOR: return "color";
		case AttributeName::DIRECTION: return "direction";
		case AttributeName::TEXT: return "value";
		case AttributeName::SRC: return "src";
		case AttributeName::FIT: return "fit";
		case AttributeName::GROW: return "grow";
		case AttributeName::ON_CLICK: return "on-click";
		case AttributeName::PLACEHOLDER: return "placeholder";
		case AttributeName::MARGIN_TOP: return "margin-top";
		case AttributeName::MARGIN_RIGHT: return "margin-right";
		case AttributeName::MARGIN_BOTTOM: return "margin-bottom";
		case AttributeName::MARGIN_LEFT: return "margin-left";
		case AttributeName::PADDING_TOP: return "padding-top";
		case AttributeName::PADDING_RIGHT: return "padding-right";
		case AttributeName::PADDING_BOTTOM: return "padding-bottom";
		case AttributeName::PADDING_LEFT: return "padding-left";
		case AttributeName::JUSTIFY_CONTENT: return "justify-content";
		case AttributeName::OPACITY: return "opacity";
		case AttributeName::VISIBLE: return "visible";
		case AttributeName::WRAP: return "wrap";
		case AttributeName::INVALID: return "invalid";
	}
	return "unknown";
}

static bool parseUnit(StringView str, ParsedUnit& out) {
	out.value = 0.0f;
	out.unit = Unit::PIXELS;
	if (str.empty()) return false;

	if (str == "fit-content") {
		out.value = 0.0f;
		out.unit = Unit::FIT_CONTENT;
		return true;
	}

	Unit unit = Unit::PIXELS;
	StringView number(str);
	u32 len = (u32)str.size();
	if (len > 0 && str.back() == '%') {
		if (len == 1) return false;
		unit = Unit::PERCENT;
		number = StringView(str.data, str.end() - 1);
	} else if (len >= 2 && *(str.end() - 2) == 'e' && str.back() == 'm') {
		if (len == 2) return false;
		unit = Unit::EM;
		number = StringView(str.data, str.end() - 2);
	}

	if (number.empty()) return false;

	const char* end = fromCString(number, out.value);
	if (!end || end != number.end()) return false;

	out.unit = unit;
	return true;
}

static bool parseTypedAttributeValue(Document& doc, AttributeName name, StringView value, Attribute& out) {
	switch (name) {
		case AttributeName::ALIGN: {
			const u32 len = (u32)value.size();
			if (len == 0) return false;
			const char* s = value.data;
			switch (len) {
				case 4: if (memcmp(s, "left", 4) == 0) { out.align = Align::LEFT; return true; } break;
				case 5: if (memcmp(s, "right", 5) == 0) { out.align = Align::RIGHT; return true; } break;
				case 6: if (memcmp(s, "center", 6) == 0) { out.align = Align::CENTER; return true; } break;
			}
			return false;
		}
		case AttributeName::ALIGN_ITEMS: {
			const u32 len = (u32)value.size();
			const char* s = value.data;
			switch (len) {
				case 3: if (memcmp(s, "end", 3) == 0) { out.align_items = AlignItems::END; return true; } break;
				case 5: if (memcmp(s, "start", 5) == 0) { out.align_items = AlignItems::START; return true; } break;
				case 6: if (memcmp(s, "center", 6) == 0) { out.align_items = AlignItems::CENTER; return true; } break;
				case 7: if (memcmp(s, "stretch", 7) == 0) { out.align_items = AlignItems::STRETCH; return true; } break;
			}
			return false;
		}
		case AttributeName::DIRECTION: {
			const u32 len = (u32)value.size();
			const char* s = value.data;
			switch (len) {
				case 3: if (memcmp(s, "row", 3) == 0) { out.direction = Direction::ROW; return true; } break;
				case 6: if (memcmp(s, "column", 6) == 0) {  out.direction = Direction::COLUMN; return true; } break;
			}
			return false;
		}
		case AttributeName::JUSTIFY_CONTENT: {
			const u32 len = (u32)value.size();
			if (len == 0) return false;
			const char* s = value.data;
			switch (value[0]) {
				case 's':
					if (len == 5 && memcmp(s, "start", 5) == 0) { out.justify = JustifyContent::START; return true; }
					if (len == 13 && memcmp(s, "space-between", 13) == 0) { out.justify = JustifyContent::SPACE_BETWEEN; return true; }
					if (len == 12 && memcmp(s, "space-around", 12) == 0) { out.justify = JustifyContent::SPACE_AROUND; return true; }
					break;
				case 'c': if (len == 6 && memcmp(s, "center", 6) == 0) { out.justify = JustifyContent::CENTER; return true; } break;
				case 'e': if (len == 3 && memcmp(s, "end", 3) == 0) { out.justify = JustifyContent::END; return true; } break;
			}
			return false;
		}
		case AttributeName::GROW: {
			float grow = 0;
			if (!fromCString(value, grow) || grow < 0 || grow != grow) return false;
			out.grow = grow;
			return true;
		}
		case AttributeName::FONT_SCALE:
		case AttributeName::FONT_SIZE: {
			float font_size = 12.0f;
			const char* end = fromCString(value, font_size);
			if (!end || end != value.end() || font_size < 0 || font_size != font_size) return false;
			out.font_size = font_size;
			return true;
		}
		case AttributeName::WIDTH:
		case AttributeName::HEIGHT:
		case AttributeName::TOP:
		case AttributeName::LEFT:
		case AttributeName::PIVOT_X:
		case AttributeName::PIVOT_Y:
		case AttributeName::MARGIN:
		case AttributeName::MARGIN_TOP:
		case AttributeName::MARGIN_RIGHT:
		case AttributeName::MARGIN_BOTTOM:
		case AttributeName::MARGIN_LEFT:
		case AttributeName::PADDING:
		case AttributeName::PADDING_TOP:
		case AttributeName::PADDING_RIGHT:
		case AttributeName::PADDING_BOTTOM:
		case AttributeName::PADDING_LEFT: {
			if (!parseUnit(value, out.parsed_unit)) return false;
			return true;
		}
		case AttributeName::VISIBLE: return parseBool(value, out.visible);
		case AttributeName::WRAP: return parseBool(value, out.wrap);
		case AttributeName::CLIPPING: return parseBool(value, out.clip);
		case AttributeName::OPACITY: return parseOpacity(value, out.opacity);
		case AttributeName::COLOR:
		case AttributeName::BG_COLOR: return parseColor(value, out.color);
		default:
			out.value = value;
			return true;
	}
}

Document::Document(IFontManager* font_manager, IAllocator& allocator, IImageManager* image_manager, ISpriteManager* sprite_manager)
	: m_elements(allocator)
	, m_stylesheet(allocator)
	, m_intern_table(allocator)
	, m_suppress_logging(false)
	, m_tokenizer()
	, m_font_manager(font_manager)
	, m_image_manager(image_manager)
	, m_sprite_manager(sprite_manager)
	, m_allocator(allocator)
	, m_canvas_size(0, 0)
	, m_content(allocator)
	, m_hovered_elements(allocator)
	, m_sprites(allocator)
	, m_id_index(allocator)
	, m_events(allocator)
	, m_root(Tag::BOX, allocator, *this)
{
	m_root.tag = Tag::BOX;
}

Document::~Document() {
	unloadSprites();
}

void Document::unloadSprites() {
	if (m_sprite_manager) {
		for (ISpriteManager::SpriteHandle handle : m_sprites) {
			if (handle) m_sprite_manager->unloadSprite(handle);
		}
	}
	m_sprites.clear();
}

// the handle of a sprite, loaded on first use and then shared by every element that names it
ISpriteManager::SpriteHandle Document::acquireSprite(StringView path) {
	if (!m_sprite_manager || path.empty()) return nullptr;

	const InternString key = m_intern_table.intern(path);
	auto iter = m_sprites.find(key);
	if (iter.isValid()) return iter.value();

	const ISpriteManager::SpriteHandle handle = m_sprite_manager->loadSprite(m_intern_table.resolve(key));
	m_sprites.insert(key, handle);
	return handle;
}

bool Document::parseAttributeValue(Element& elem, AttributeName name, StringView value) {
	if (name == AttributeName::ON_CLICK && elem.tag != Tag::BOX) {
		error(m_tokenizer.m_current_token.value, m_tokenizer, "attribute 'on-click' is allowed only on [box]");
		return false;
	}
	if (name == AttributeName::TEXT) {
		if (elem.tag == Tag::INPUT) elem.setInputText(value, (u32)value.size());
		else elem.text = value;
		return true;
	}

	Attribute attr;
	attr.type = name;
	attr.source = AttributeSource::ELEMENT;
	if (!parseTypedAttributeValue(*this, name, value, attr)) {
		error(value, m_tokenizer, "invalid value '", value, "' for attribute '", attributeNameToString(name), "'");
		return false;
	}
	elem.attributes.push(attr);
	return true;
}

template <AttributeName N, typename T>
static void upsertAttribute(Element& elem, const T& value, AttributeSource source) {
	const int incoming_prio = sourcePriority(source);
	
	for (const Attribute& attr : elem.attributes) {
		if (attr.type != N) continue;
		if (sourcePriority(attr.source) > incoming_prio) return;
	}
	
	for (i32 i = elem.attributes.size() - 1; i >= 0; --i) {
		const Attribute& attr = elem.attributes[i];
		if (attr.type != N) continue;
		if (sourcePriority(attr.source) <= incoming_prio) {
			elem.attributes.erase(i);
		}
	}
	
	Attribute& attr = elem.attributes.emplace();
	attr.type = N;
	if constexpr (N == AttributeName::DIRECTION) attr.direction = value;
	else if constexpr (N == AttributeName::ALIGN) attr.align = value;
	else if constexpr (N == AttributeName::JUSTIFY_CONTENT) attr.justify = value;
	else if constexpr (N == AttributeName::ALIGN_ITEMS) attr.align_items = value;
	else if constexpr (N == AttributeName::VISIBLE) attr.visible = value;
	else if constexpr (N == AttributeName::WRAP) attr.wrap = value;
	else if constexpr (N == AttributeName::CLIPPING) attr.clip = value;
	else if constexpr (N == AttributeName::OPACITY) attr.opacity = value;
	else if constexpr (N == AttributeName::WIDTH) {
		if (!parseUnit(value, attr.parsed_unit)) {
			logError("invalid value '", value, "' for attribute '", attributeNameToString(N), "'");
		}
	}
	else attr.value = value;
	attr.source = source;
}

static void upsertAttribute(Element& elem, const Attribute& incoming, AttributeSource source) {
	const int incoming_prio = sourcePriority(source);

	for (const Attribute& attr : elem.attributes) {
		if (attr.type != incoming.type) continue;
		if (sourcePriority(attr.source) > incoming_prio) return;
	}

	for (i32 i = elem.attributes.size() - 1; i >= 0; --i) {
		const Attribute& attr = elem.attributes[i];
		if (attr.type != incoming.type) continue;
		if (sourcePriority(attr.source) <= incoming_prio) {
			elem.attributes.erase(i);
		}
	}

	Attribute& attr = elem.attributes.emplace();
	attr = incoming;
	attr.source = source;
}

enum class PositionAnchor : u8 {
	START,
	CENTER,
	END
};

static ParsedUnit toAnchorUnit(PositionAnchor anchor) {
	switch (anchor) {
		case PositionAnchor::START: return {0, Unit::PERCENT};
		case PositionAnchor::CENTER: return {50, Unit::PERCENT};
		case PositionAnchor::END: return {100, Unit::PERCENT};
	}
	return {0, Unit::PERCENT};
}

static bool parsePositionPreset(StringView value, PositionAnchor& horizontal, PositionAnchor& vertical) {
	if (value == "center" || value == "middle-center") {
		horizontal = PositionAnchor::CENTER;
		vertical = PositionAnchor::CENTER;
		return true;
	}
	if (value == "top-left") {
		horizontal = PositionAnchor::START;
		vertical = PositionAnchor::START;
		return true;
	}
	if (value == "top-center") {
		horizontal = PositionAnchor::CENTER;
		vertical = PositionAnchor::START;
		return true;
	}
	if (value == "top-right") {
		horizontal = PositionAnchor::END;
		vertical = PositionAnchor::START;
		return true;
	}
	if (value == "middle-left") {
		horizontal = PositionAnchor::START;
		vertical = PositionAnchor::CENTER;
		return true;
	}
	if (value == "middle-right") {
		horizontal = PositionAnchor::END;
		vertical = PositionAnchor::CENTER;
		return true;
	}
	if (value == "bottom-left") {
		horizontal = PositionAnchor::START;
		vertical = PositionAnchor::END;
		return true;
	}
	if (value == "bottom-center") {
		horizontal = PositionAnchor::CENTER;
		vertical = PositionAnchor::END;
		return true;
	}
	if (value == "bottom-right") {
		horizontal = PositionAnchor::END;
		vertical = PositionAnchor::END;
		return true;
	}
	return false;
}

bool Document::tryConsume(Token::Type type, Token* out_token) {
	if (m_tokenizer.m_current_token.type != type) return false;
	if (out_token) *out_token = m_tokenizer.m_current_token;
	m_tokenizer.m_current_token = m_tokenizer.nextToken();
	return true;
}

bool Document::consume(Token::Type type, Token* out_token) {
	Token t;
	if (!tryConsume(type, &t)) {
		error(m_tokenizer.m_current_token.value, m_tokenizer, "expected ", tokenTypeToString(type), ", got ", tokenTypeToString(t.type));
		return false;
	}
	if (out_token) *out_token = t;
	return true;
}

bool Document::parseStyleBlock() {
	if (!consume(Token::LBRACE)) return false;
	
	// Parse style rules inside the block
	for (;;) {
		Token token = m_tokenizer.consumeToken();
		// TODO test for unclosed style block
		if (token.type == Token::RBRACE) return true;
		
		StyleRule& rule = m_stylesheet.m_rules.emplace(m_allocator);

		const char* selector_start = token.value.data;
		while(token.type != Token::LBRACE) {
			switch (token.type) {
				case Token::DOLLAR:
				case Token::IDENTIFIER:
					error(token.value, m_tokenizer, "unsupported selector, got ", tokenTypeToString(token.type));
					return false;
				case Token::COLON:
				case Token::DOT: {
					Token id_token;
					if (!consume(Token::IDENTIFIER, &id_token)) return false;
					rule.classes.push(m_intern_table.intern(StringView(token.value.data, id_token.value.end())));
					break;
				}
				default:
					error(token.value, m_tokenizer, "expected selector, got ", tokenTypeToString(token.type));
					return false;
			}
			token = m_tokenizer.consumeToken();
		}

		// parse style attributes
		for (;;) {
			token = m_tokenizer.consumeToken();
			// TODO test for unclosed rule
			if (token.type == Token::RBRACE) break;
			
			if (token.type != Token::IDENTIFIER) {
				error(token.value, m_tokenizer, "expected style property name or '}', got ", tokenTypeToString(token.type));
				return false;
			}

			StringView name = token.value;
			if (!consume(Token::COLON)) return false;

			token = m_tokenizer.consumeToken();
			if (token.type != Token::IDENTIFIER && token.type != Token::STRING && token.type != Token::NUMBER && token.type != Token::PERCENTAGE && token.type != Token::COLOR && token.type != Token::EM) {
				error(token.value, m_tokenizer, "expected style property value, got ", tokenTypeToString(token.type));
				return false;
			}
			
			Attribute& attr = rule.attributes.emplace();
			attr.type = parseAttributeName(name);
			attr.source = AttributeSource::STYLESHEET;
			if (attr.type == AttributeName::INVALID) {
				error(name, m_tokenizer, "unknown attribute '", name, "'");
				return false;
			}
			if (!parseTypedAttributeValue(*this, attr.type, token.value, attr)) {
				error(token.value, m_tokenizer, "invalid value '", token.value, "' for attribute '", attributeNameToString(attr.type), "'");
				return false;
			}
			
			if (!consume(Token::SEMICOLON)) return false;
		}
	}
}

// [doc reference-width=1920 reference-height=1080 match=height min-scale=0.5 max-scale=4] { ... }
// Optional, at the root level, once per file. The size the document was designed for: pixel and font-size values are scaled by
// canvas size / reference size instead of the OS DPI scale. With a body its content are the root elements, without one the root elements follow it.
bool Document::parseDocTag() {
	// "[doc" is consumed
	while (!tryConsume(Token::RBRACKET)) {
		Token name;
		if (!consume(Token::IDENTIFIER, &name)) return false;
		if (!consume(Token::EQUALS)) return false;
		const Token value = m_tokenizer.consumeToken();

		if (name.value == "match") {
			if (value.type != Token::IDENTIFIER) {
				error(value.value, m_tokenizer, "expected height, width, min or max, got ", tokenTypeToString(value.type));
				return false;
			}
			if (value.value == "height") m_scale_match = ScaleMatch::HEIGHT;
			else if (value.value == "width") m_scale_match = ScaleMatch::WIDTH;
			else if (value.value == "min") m_scale_match = ScaleMatch::MIN;
			else if (value.value == "max") m_scale_match = ScaleMatch::MAX;
			else {
				error(value.value, m_tokenizer, "invalid match '", value.value, "', expected height, width, min or max");
				return false;
			}
			continue;
		}

		float* target = nullptr;
		if (name.value == "reference-width") target = &m_reference_width;
		else if (name.value == "reference-height") target = &m_reference_height;
		else if (name.value == "min-scale") target = &m_min_scale;
		else if (name.value == "max-scale") target = &m_max_scale;
		else {
			error(name.value, m_tokenizer, "unknown [doc] attribute '", name.value, "'");
			return false;
		}
		float v = 0;
		const char* end = value.type == Token::NUMBER ? fromCString(value.value, v) : nullptr;
		if (!end || end != value.value.end() || v < 0 || v != v) {
			error(value.value, m_tokenizer, "invalid value '", value.value, "' for '", name.value, "', expected a non-negative number");
			return false;
		}
		*target = v;
	}

	if (!tryConsume(Token::LBRACE)) return true;
	return parseElements(0xFFFF'FFFF, true);
}

static Color withAlpha(Color color, u8 alpha) {
	color.a = alpha;
	return color;
}

// the edges of a [path] fade to transparent over this distance outside the shape, in element-local units
static constexpr float path_feather = 1.f;

bool Document::parsePath(u32 parent_index, StringView location) {
	if (parent_index == 0xFFFF'FFFF || m_elements[parent_index].tag != Tag::CANVAS) {
		error(location, m_tokenizer, "[path] must be inside a [canvas]");
		return false;
	}
	Element& canvas = m_elements[parent_index];

	float width = 1;
	bool closed = false;
	bool filled = false;
	bool has_width = false;
	for (;;) {
		if (tryConsume(Token::RBRACKET)) break;
		Token name;
		if (!consume(Token::IDENTIFIER, &name)) return false;
		if (!consume(Token::EQUALS)) return false;
		Token value = m_tokenizer.consumeToken();

		bool* flag = nullptr;
		if (name.value == "width") {
			const char* end = value.type == Token::NUMBER ? fromCString(value.value, width) : nullptr;
			if (!end || end != value.value.end() || !(width > 0)) {
				error(value.value, m_tokenizer, "invalid value '", value.value, "' for [path] attribute 'width', expected a positive number");
				return false;
			}
			has_width = true;
			continue;
		}
		else if (name.value == "filled") flag = &filled;
		else if (name.value == "closed") flag = &closed;
		else {
			error(name.value, m_tokenizer, "unknown [path] attribute '", name.value, "'");
			return false;
		}
		if (value.type != Token::IDENTIFIER || !parseBool(value.value, *flag)) {
			error(value.value, m_tokenizer, "invalid value '", value.value, "' for [path] attribute '", name.value, "', expected true or false");
			return false;
		}
	}

	if (m_tokenizer.peekToken().type != Token::LBRACE) {
		error(location, m_tokenizer, "[path] needs a body with points, e.g. [path] { 0,0 10,0 }");
		return false;
	}

	// points are separated by whitespace, invalid ones are logged and skipped. A point is "x,y" with optional "#color"
	// and "@u,v", in that order. Without "#color" it takes the previous point's color, the uv is 0,0
	Array<Draw2D::Vertex> points(m_allocator);
	Color color = Color::WHITE;
	const char* p = m_tokenizer.peekToken().value.end(); // just after '{'
	const char* const body_end = m_tokenizer.m_document.end();
	auto read_float = [&](float& out) {
		const char* r = fromCString(StringView{p, body_end}, out);
		if (!r || r == p) return false;
		p = r;
		return true;
	};
	auto read_comma = [&]() {
		if (p == body_end || *p != ',') return false;
		++p;
		return true;
	};
	while (p != body_end && *p != '}') {
		if (UITokenizer::isWhitespace(*p)) {
			++p;
			continue;
		}
		const char* start = p;

		float x, y, u = 0, v = 0;
		Color point_color = color;
		bool has_color = false;
		bool ok = read_float(x) && read_comma() && read_float(y);
		if (ok && p != body_end && *p == '#') {
			has_color = true;
			const char* color_end = p + 1;
			while (color_end != body_end && (color_end - p) < 9 && UITokenizer::isHexDigit(*color_end)) ++color_end;
			ok = parseColor(StringView{p, color_end}, point_color);
			p = color_end;
		}
		if (ok && p != body_end && *p == '@') {
			++p;
			ok = read_float(u) && read_comma() && read_float(v);
		}
		ok = ok && (p == body_end || *p == '}' || UITokenizer::isWhitespace(*p));
		if (!ok) {
			// skip the rest of the bad token so the next point starts clean
			while (p != body_end && *p != '}' && !UITokenizer::isWhitespace(*p)) ++p;
			error(location, m_tokenizer, "invalid [path] point '", StringView{start, p}, "', ignored");
			continue;
		}
		const Draw2D::Vertex point = {Vec2(x, y), Vec2(u, v), point_color};
		if (points.size() == 0 && !has_color) {
			error(location, m_tokenizer, "the first [path] point needs a color, e.g. { 0,0#ff0000 10,0 }");
			return false;
		}
		// identical consecutive vertices would make empty segments, same position with different color/uv is kept
		if (points.size() > 0) {
			const Draw2D::Vertex& last = points[points.size() - 1];
			if (last.pos == point.pos && last.uv == point.uv && last.color == point.color) continue;
		}
		points.push(point);
		color = point.color;
	}
	if (p == body_end) {
		error(location, m_tokenizer, "unclosed [path] body");
		return false;
	}
	// move the tokenizer past the closing }
	m_tokenizer.m_current = p + 1;
	m_tokenizer.m_current_token = m_tokenizer.nextToken();

	if (!canvas.canvas_geometry) {
		canvas.canvas_geometry = LUMIX_NEW(m_allocator, CanvasGeometry)(m_allocator);
	}
	CanvasGeometry& geometry = *canvas.canvas_geometry;

	const u32 n = points.size();

	// the fill is the polygon through points, triangulated by ear clipping, so it can be concave. Colors and uvs are
	// interpolated across the triangles
	if (filled && n >= 3) {
		const u32 fill_base = (u32)geometry.vertices.size();
		for (u32 i = 0; i < n; ++i) {
			geometry.vertices.push(points[i]);
		}

		float area = 0;
		for (u32 i = 0; i < n; ++i) {
			const Vec2 a = points[i].pos;
			const Vec2 b = points[(i + 1) % n].pos;
			area += a.x * b.y - b.x * a.y;
		}
		const float orient = area < 0 ? -1.f : 1.f;
		auto cross2 = [](Vec2 o, Vec2 a, Vec2 b) { return (a.x - o.x) * (b.y - o.y) - (a.y - o.y) * (b.x - o.x); };

		Array<u32> remaining(m_allocator);
		for (u32 i = 0; i < n; ++i) remaining.push(i);
		while (remaining.size() > 3) {
			const u32 count = remaining.size();
			u32 ear = 0xFFFF'FFFF;
			for (u32 i = 0; i < count && ear == 0xFFFF'FFFF; ++i) {
				const Vec2 a = points[remaining[(i + count - 1) % count]].pos;
				const Vec2 b = points[remaining[i]].pos;
				const Vec2 c = points[remaining[(i + 1) % count]].pos;
				if (cross2(a, b, c) * orient <= 0) continue; // reflex or degenerate corner
				bool empty = true;
				for (u32 k = 0; k < count && empty; ++k) {
					if (k == i || k == (i + count - 1) % count || k == (i + 1) % count) continue;
					const Vec2 q = points[remaining[k]].pos;
						if (q == a || q == b || q == c) continue; // duplicated vertex (e.g. a bridge to a hole), not inside
					empty = !(cross2(a, b, q) * orient >= 0 && cross2(b, c, q) * orient >= 0 && cross2(c, a, q) * orient >= 0);
				}
				if (empty) ear = i;
			}
			if (ear == 0xFFFF'FFFF) ear = 0; // self-intersecting input, clip something anyway to terminate
			geometry.indices.push(fill_base + remaining[(ear + count - 1) % count]);
			geometry.indices.push(fill_base + remaining[ear]);
			geometry.indices.push(fill_base + remaining[(ear + 1) % count]);
			remaining.erase(ear);
		}
		geometry.indices.push(fill_base + remaining[0]);
		geometry.indices.push(fill_base + remaining[1]);
		geometry.indices.push(fill_base + remaining[2]);

		// feathering: the edges fade to transparent over path_feather outside the polygon. Each edge gets a quad, and each convex
		// corner a triangle for the gap between the quads of its two edges. Reflex corners are covered by the quads already
		auto outward = [&](const Draw2D::Vertex& a, const Draw2D::Vertex& b) -> Vec2 {
			const float len = length(b.pos - a.pos);
			if (len == 0) return Vec2(0, 0);
			return Vec2((b.pos.y - a.pos.y) / len * path_feather * orient, -(b.pos.x - a.pos.x) / len * path_feather * orient);
		};
		for (u32 i = 0; i < n; ++i) {
			const Draw2D::Vertex& a = points[i];
			const Draw2D::Vertex& b = points[(i + 1) % n];
			const Vec2 out = outward(a, b);
			const u32 base = (u32)geometry.vertices.size();
			geometry.vertices.push({a.pos, a.uv, a.color});
			geometry.vertices.push({b.pos, b.uv, b.color});
			geometry.vertices.push({b.pos + out, b.uv, withAlpha(b.color, 0)});
			geometry.vertices.push({a.pos + out, a.uv, withAlpha(a.color, 0)});
			geometry.indices.push(base);
			geometry.indices.push(base + 1);
			geometry.indices.push(base + 2);
			geometry.indices.push(base);
			geometry.indices.push(base + 2);
			geometry.indices.push(base + 3);

			const Draw2D::Vertex& prev = points[(i + n - 1) % n];
			if (cross2(prev.pos, a.pos, b.pos) * orient <= 0) continue;
			const Vec2 out_prev = outward(prev, a);
			const u32 corner = (u32)geometry.vertices.size();
			geometry.vertices.push({a.pos, a.uv, a.color});
			geometry.vertices.push({a.pos + out_prev, a.uv, withAlpha(a.color, 0)});
			geometry.vertices.push({a.pos + out, a.uv, withAlpha(a.color, 0)});
			geometry.indices.push(corner);
			geometry.indices.push(corner + 1);
			geometry.indices.push(corner + 2);
		}
	}

	// a filled path is only stroked if it has an explicit width
	if (filled && !has_width) return true;

	// strokes the polyline through points: a quad per segment and a bevel triangle on the outer side of each corner.
	// Colors and uvs are interpolated across each segment. Zero-length segments are skipped, a closed loop does not repeat its first point
	if (n < 2) return true;

	// the outline of a filled path is always closed
	const bool stroke_closed = closed || filled;
	const float h = width * 0.5f;
	const u32 segments = stroke_closed ? n : n - 1;
	for (u32 i = 0; i < segments; ++i) {
		const Draw2D::Vertex& a = points[i];
		const Draw2D::Vertex& b = points[(i + 1) % n];
		const float len = length(b.pos - a.pos);
		if (len == 0) continue;
		const Vec2 nrm((a.pos.y - b.pos.y) / len * h, (b.pos.x - a.pos.x) / len * h);

		const u32 base = (u32)geometry.vertices.size();
		geometry.vertices.push({a.pos + nrm, a.uv, a.color});
		geometry.vertices.push({b.pos + nrm, b.uv, b.color});
		geometry.vertices.push({b.pos - nrm, b.uv, b.color});
		geometry.vertices.push({a.pos - nrm, a.uv, a.color});
		geometry.indices.push(base);
		geometry.indices.push(base + 1);
		geometry.indices.push(base + 2);
		geometry.indices.push(base);
		geometry.indices.push(base + 2);
		geometry.indices.push(base + 3);

		// feathering, on both sides of the segment: from the edge of the stroke out to path_feather, fading to transparent
		const Vec2 feather_nrm = nrm * (path_feather / h);
		for (u32 side = 0; side < 2; ++side) {
			const float s = side == 0 ? 1.f : -1.f;
			const Vec2 o = nrm * s;
			const Vec2 f = feather_nrm * s;
			const u32 fringe = (u32)geometry.vertices.size();
			geometry.vertices.push({a.pos + o, a.uv, a.color});
			geometry.vertices.push({b.pos + o, b.uv, b.color});
			geometry.vertices.push({b.pos + o + f, b.uv, withAlpha(b.color, 0)});
			geometry.vertices.push({a.pos + o + f, a.uv, withAlpha(a.color, 0)});
			geometry.indices.push(fringe);
			geometry.indices.push(fringe + 1);
			geometry.indices.push(fringe + 2);
			geometry.indices.push(fringe);
			geometry.indices.push(fringe + 2);
			geometry.indices.push(fringe + 3);
		}
	}

	// the corners: open paths only have the inner points, closed ones every point
	const u32 corners = stroke_closed ? n : n - 2;
	for (u32 k = 0; k < corners; ++k) {
		const u32 j = stroke_closed ? k : k + 1;
		const Draw2D::Vertex& pt = points[j];
		const Vec2 d0 = points[j].pos - points[(j + n - 1) % n].pos;
		const Vec2 d1 = points[(j + 1) % n].pos - points[j].pos;
		const float len0 = length(d0);
		const float len1 = length(d1);
		if (len0 == 0 || len1 == 0) continue;
		const float cross = (d0.x * d1.y - d0.y * d1.x) / (len0 * len1);
		if (cross > -1e-6f && cross < 1e-6f) continue;

		// a left turn (cross > 0) has its outer side on the right, and the other way around
		const float s = cross > 0 ? -h : h;
		const Vec2 n0((-d0.y / len0) * s, (d0.x / len0) * s);
		const Vec2 n1((-d1.y / len1) * s, (d1.x / len1) * s);
		const u32 base = (u32)geometry.vertices.size();
		geometry.vertices.push({pt.pos, pt.uv, pt.color});
		geometry.vertices.push({pt.pos + n0, pt.uv, pt.color});
		geometry.vertices.push({pt.pos + n1, pt.uv, pt.color});
		geometry.indices.push(base);
		geometry.indices.push(base + 1);
		geometry.indices.push(base + 2);

		// feathering on the outer side of the corner, continuing the fringes of the two segments
		const Vec2 f0 = n0 * (path_feather / h);
		const Vec2 f1 = n1 * (path_feather / h);
		const u32 fringe = (u32)geometry.vertices.size();
		geometry.vertices.push({pt.pos + n0, pt.uv, pt.color});
		geometry.vertices.push({pt.pos + n1, pt.uv, pt.color});
		geometry.vertices.push({pt.pos + n1 + f1, pt.uv, withAlpha(pt.color, 0)});
		geometry.vertices.push({pt.pos + n0 + f0, pt.uv, withAlpha(pt.color, 0)});
		geometry.indices.push(fringe);
		geometry.indices.push(fringe + 1);
		geometry.indices.push(fringe + 2);
		geometry.indices.push(fringe);
		geometry.indices.push(fringe + 2);
		geometry.indices.push(fringe + 3);
	}
	return true;
}

void Document::setSourceRange(u32 element_idx, const char* begin, const char* end) {
	if (!m_source_map) return;
	const char* doc_begin = m_tokenizer.m_document.data;
	m_source_map->set(element_idx, u32(begin - doc_begin), u32(end - doc_begin));
}

bool Document::parseElements(u32 parent_index, bool doc_body) {
	// the root level, where a stray } ends the file and EOF is fine: the body of [doc] is not it, its } closes the body
	const bool is_root = parent_index == 0xFFFF'FFFF && !doc_body;
	for (;;) {
		Token token = m_tokenizer.consumeToken();

		switch (token.type) {

			case Token::EOF: 
				if (!is_root) {
					error(token.value, m_tokenizer, "unexpected EOF, unclosed block");
					return false;
				}
				return true;
			case Token::RBRACKET: error(token.value, m_tokenizer, "unexpected ']'"); return false;
			case Token::TEXT: {
				Element& elem = m_elements.emplace(Tag::SPAN, m_allocator, *this);
				elem.index = m_elements.size() - 1;
				if (parent_index != 0xFFFF'FFFF) {
					m_elements[parent_index].children.push(elem.index);
					elem.parent = parent_index;
				} else {
					m_root.children.push(elem.index);
					elem.parent = -1;
				}
				elem.text = token.value;
				
				setSourceRange(elem.index, elem.text.data, elem.text.end());
				// Accumulate consecutive text tokens
				bool is_break = false;
				while (!is_break) {
					Token next = m_tokenizer.peekToken();
					switch (next.type) {
						case Token::TEXT:
							elem.text.length = next.value.end() - elem.text.data;
							m_tokenizer.consumeToken();
							break;
						case Token::LBRACKET: is_break = true; break;
						case Token::RBRACE:
							if (is_root) {
								error(token.value, m_tokenizer, "unexpected right brace");
								return false;
							}
							m_tokenizer.consumeToken();
							setSourceRange(elem.index, elem.text.data, elem.text.end());
							return true;
						case Token::EOF:
							if (is_root) { setSourceRange(elem.index, elem.text.data, elem.text.end()); return true; }
							error(token.value, m_tokenizer, "unexpected EOF");
							return false;
						default:
							elem.text.length = next.value.end() - elem.text.data;
							if (next.type == Token::STRING) {
								elem.text.length += 1;
							}
							m_tokenizer.consumeToken();
							break;
					}
				}
				setSourceRange(elem.index, elem.text.data, elem.text.end());
				break;
			}
			case Token::RBRACE:
				if (is_root) {
					error(token.value, m_tokenizer, "unexpected '}' at root level");
					return false;
				}
				return true; // end of block
			case Token::LBRACKET: {
				const char* tag_begin = token.value.data;
				if (!consume(Token::IDENTIFIER, &token)) return false;

				Tag tag = parseTag(token.value);
				if (tag == Tag::INVALID) {
					if (token.value == "style") {
						if (parent_index != 0xffff'FFFF) {
							error(token.value, m_tokenizer, "[style] must be at the root level");
							return false;
						}
						if (!consume(Token::RBRACKET, &token)) return false;
						if (!parseStyleBlock()) return false;
						continue;
					}
					if (token.value == "doc") {
						if (!is_root) {
							error(token.value, m_tokenizer, "[doc] must be at the root level");
							return false;
						}
						if (m_has_doc_tag) {
							error(token.value, m_tokenizer, "duplicate [doc]");
							return false;
						}
						m_has_doc_tag = true;
						if (!parseDocTag()) return false;
						continue;
					}
					// [path] is not an element, it adds its stroke to the parent [canvas]
					if (token.value == "path") {
						if (!parsePath(parent_index, token.value)) return false;
						continue;
					}
					error(token.value, m_tokenizer, "unknown tag '", token.value, "'");
					return false;
				}

				Element& elem = m_elements.emplace(tag, m_allocator, *this);
				elem.index = m_elements.size() - 1;
				if (parent_index != 0xFFFF'FFFF) {
					m_elements[parent_index].children.push(elem.index);
					elem.parent = parent_index;
				} else {
					m_root.children.push(elem.index);
					elem.parent = -1;
				}

				Token rbracket;
				// Parse element attributes: key="value" pairs enclosed in []
				for (;;) {
					if (tryConsume(Token::RBRACKET, &rbracket)) break;
					Token name_token;
					Token peeked = m_tokenizer.peekToken();
					// id
					if (peeked.type == Token::DOLLAR) {
						if (!consume(Token::DOLLAR)) return false;
						if (!consume(Token::IDENTIFIER, &name_token)) return false;	
						elem.id = name_token.value;
						continue;
					}

					// class
					if (peeked.type == Token::DOT) {
						const char* dot = m_tokenizer.peekToken().value.data;
						if (!consume(Token::DOT)) return false;
						if (!consume(Token::IDENTIFIER, &name_token)) return false;	
						InternString class_id = m_intern_table.intern({dot, name_token.value.end()});
						if (!hasClassId(elem.classes, class_id)) {
							elem.classes.push(class_id);
						}
						continue;
					}

					// attribute
					if (!consume(Token::IDENTIFIER, &name_token)) return false;
					if (!consume(Token::EQUALS)) return false;
			
					Token value = m_tokenizer.consumeToken();
					if (value.type != Token::STRING && value.type != Token::IDENTIFIER && value.type != Token::NUMBER && value.type != Token::PERCENTAGE && value.type != Token::EM && value.type != Token::COLOR) {
						error(value.value, m_tokenizer, "expected attribute value, got ", tokenTypeToString(value.type));
						return false;
					}

					AttributeName name = parseAttributeName(name_token.value);
					if (name == AttributeName::INVALID) {
						error(name_token.value, m_tokenizer, "unknown attribute '", name_token.value, "'");
						return false;
					}
					if ((name == AttributeName::COLOR || name == AttributeName::BG_COLOR) && value.type != Token::COLOR) {
						error(value.value, m_tokenizer, "invalid value '", value.value, "' for attribute '", attributeNameToString(name), "'");
						return false;
					}
					if (!parseAttributeValue(elem, name, value.value)) return false;
					token = m_tokenizer.peekToken();
				}

				// the source range of an element is its opening tag
				setSourceRange(elem.index, tag_begin, rbracket.value.end());
				if (tryConsume(Token::LBRACE)) {
					// parse children
					if (!parseElements(elem.index)) {
						logError(m_tokenizer.m_filename, "(", m_tokenizer.getLine(), "): failed to parse element children");
						return false;
					}
				}
				break;
			}
			default: {
				Element& elem = m_elements.emplace(Tag::SPAN, m_allocator, *this);
				elem.index = m_elements.size() - 1;
				if (parent_index != 0xFFFF'FFFF) {
					m_elements[parent_index].children.push(elem.index);
					elem.parent = parent_index;
				} else {
					m_root.children.push(elem.index);
					elem.parent = -1;
				}
				if (token.type == Token::STRING) {
					elem.text = StringView{token.value.data - 1, token.value.end() + 1};
				} else {
					elem.text = token.value;
				}
				setSourceRange(elem.index, elem.text.data, elem.text.end());
				bool is_break = false;
				while (!is_break) {
					Token next = m_tokenizer.peekToken();
					switch (next.type) {
						case Token::ERROR: return false;
						case Token::UNDEFINED: return false;
						case Token::EOF: 
							if (is_root) { setSourceRange(elem.index, elem.text.data, elem.text.end()); return true; }

							error(token.value, m_tokenizer, "unexpected EOF");
							return false;
						case Token::LBRACKET: is_break = true; break; // start of an element
						case Token::RBRACE: 
							if (is_root) {
								error(token.value, m_tokenizer, "unexpected right brace");
								return false;
							}
							m_tokenizer.consumeToken();
							setSourceRange(elem.index, elem.text.data, elem.text.end());
							return true; // end of the parent container
						case Token::TEXT:
							// Include TEXT tokens in the element value
							elem.text.length = next.value.end() - elem.text.data;
							m_tokenizer.consumeToken();
							break;
						default: 
							elem.text.length = next.value.end() - elem.text.data;
							if (next.type == Token::STRING) {
								elem.text.length += 1;
							}
							m_tokenizer.consumeToken();
							break;
					}
				}
				setSourceRange(elem.index, elem.text.data, elem.text.end());
				break;
			}
		}
	}
}

Element::Element(Element&& rhs)
	: m_document(rhs.m_document)
	, tag(rhs.tag)
	, children(rhs.children.move())
	, attributes(rhs.attributes.move())
	, classes(rhs.classes.move())
	, id(rhs.id)
	, position_mode(rhs.position_mode)
	, left(rhs.left)
	, top(rhs.top)
	, position(rhs.position)
	, size(rhs.size)
	, text(rhs.text)
	, lines(rhs.lines.move())
	, input_value(rhs.input_value.move())
	, canvas_geometry(rhs.canvas_geometry)
	, sprite_handle(rhs.sprite_handle)
	, image_handle(rhs.image_handle)
	, font_size(rhs.font_size)
	, color(rhs.color)
	, opacity(rhs.opacity)
	, bg_color(rhs.bg_color)
	, margins(rhs.margins)
	, paddings(rhs.paddings)
	, direction(rhs.direction)
	, justify_content(rhs.justify_content)
	, align_items(rhs.align_items)
	, text_align(rhs.text_align)
	, grow(rhs.grow)
	, wrap(rhs.wrap)
	, visible(rhs.visible)
	, clipping(rhs.clipping)
	, caret(rhs.caret)
	, width_unit(rhs.width_unit)
	, height_unit(rhs.height_unit)
	, pivot_x_unit(rhs.pivot_x_unit)
	, pivot_y_unit(rhs.pivot_y_unit)
	, font_handle(rhs.font_handle)
	, parent(rhs.parent)
	, index(rhs.index)
{
	rhs.font_handle = nullptr;
	rhs.sprite_handle = nullptr;
	rhs.image_handle = nullptr;
	rhs.canvas_geometry = nullptr;
}

Element::~Element() {
	if (font_handle) {
		m_document.m_font_manager->unloadFont(font_handle);
	}
	if (m_document.m_image_manager && image_handle) {
		m_document.m_image_manager->unloadImage(image_handle);
	}
	if (canvas_geometry) {
		LUMIX_DELETE(m_document.m_allocator, canvas_geometry);
	}
}

void Element::setFontHandle(IFontManager::FontHandle handle) {
	if (font_handle) {
		m_document.m_font_manager->unloadFont(font_handle);
	}
	font_handle = handle;
}

void Element::setImageHandle(IImageManager::ImageHandle image_handle) {
	if (m_document.m_image_manager && this->image_handle) {
		m_document.m_image_manager->unloadImage(this->image_handle);
	}
	this->image_handle = image_handle;
}

void Element::setVisible(bool show) {
	upsertAttribute<AttributeName::VISIBLE>(*this, show, AttributeSource::ELEMENT);

	if (visible == show) return;
	visible = show;
	m_document.invalidateLayout();
}

void Element::setBGImage(const Path& path) {
	// since we can't ensure path lifetime, we store the path in intern string table
	InternString s = m_document.m_intern_table.intern(path);
	StringView sv = m_document.m_intern_table.resolve(s);
	upsertAttribute<AttributeName::BG_IMAGE>(*this, sv, AttributeSource::ELEMENT);
	setSpriteHandle(m_document.acquireSprite(sv));

}

void Element::setGeometry(Span<const Vertex> vertices, Span<const u32> indices) {
	if (tag != Tag::CANVAS) {
		logError("setGeometry: element is not a [canvas]");
		return;
	}
	if (indices.size() % 3 != 0) {
		logError("setGeometry: index count must be a multiple of 3");
		return;
	}
	for (u32 idx : indices) {
		if (idx >= vertices.size()) {
			logError("setGeometry: index ", idx, " is out of range");
			return;
		}
	}

	if (vertices.size() == 0) {
		clearGeometry();
		return;
	}

	if (!canvas_geometry) {
		canvas_geometry = LUMIX_NEW(m_document.m_allocator, CanvasGeometry)(m_document.m_allocator);
	}
	canvas_geometry->vertices.clear();
	for (const Vertex& v : vertices) {
		const Color color(v.r, v.g, v.b, v.a);
		canvas_geometry->vertices.push({Vec2(v.x, v.y), Vec2(v.u, v.v), color});
	}
	canvas_geometry->indices.clear();
	for (u32 idx : indices) canvas_geometry->indices.push(idx);
}

void Element::clearGeometry() {
	if (canvas_geometry) {
		LUMIX_DELETE(m_document.m_allocator, canvas_geometry);
		canvas_geometry = nullptr;
	}
}

StringView Element::getText() const {
	return text;
}

static u32 utf8Prev(StringView s, u32 pos) {
	if (pos == 0) return 0;
	--pos;
	while (pos > 0 && (s.data[pos] & 0xC0) == 0x80) --pos;
	return pos;
}

static u32 utf8Next(StringView s, u32 pos) {
	if (pos >= s.size()) return (u32)s.size();
	++pos;
	while (pos < s.size() && (s.data[pos] & 0xC0) == 0x80) ++pos;
	return pos;
}

void Document::setFocus(u32 element_index) {
	if (m_focus == element_index) return;
	if (m_focus != Event::INVALID_ELEMENT_INDEX) removeClassRaw(m_focus, ":focus");
	m_focus = element_index;
	if (m_focus != Event::INVALID_ELEMENT_INDEX) addClassRaw(m_focus, ":focus");
}

// a focused [input] that was hidden (itself or an ancestor, e.g. its window was closed) no longer takes the keyboard
void Document::dropHiddenFocus() {
	if (m_focus == Event::INVALID_ELEMENT_INDEX) return;

	for (const Element* e = &m_elements[m_focus]; e; e = e->parent >= 0 ? &m_elements[e->parent] : nullptr) {
		if (!e->visible) {
			setFocus(Event::INVALID_ELEMENT_INDEX);
			return;
		}
	}
}

void Document::blur() {
	setFocus(Event::INVALID_ELEMENT_INDEX);
}

void Element::setInputText(StringView value, u32 caret_pos) {
	ASSERT(tag == Tag::INPUT);
	if (value.data != input_value.begin()) { // not the current value itself
		input_value.resize((u32)value.size());
		if (!value.empty()) memcpy(input_value.begin(), value.data, value.size());
	}
	text = StringView(input_value.begin(), (u64)input_value.size());
	caret = minimum(caret_pos, (u32)input_value.size());
}

// inserts at the caret
static void insertIntoInput(Element& input, StringView inserted) {
	Array<char>& v = input.input_value;
	const u32 caret = minimum(input.caret, (u32)v.size());
	const u32 old_size = (u32)v.size();
	v.resize(old_size + (u32)inserted.size());
	memmove(v.begin() + caret + inserted.size(), v.begin() + caret, old_size - caret);
	memcpy(v.begin() + caret, inserted.data, inserted.size());
	input.setInputText(StringView(v.begin(), (u64)v.size()), caret + (u32)inserted.size());
}

// removes the bytes [from, to) and puts the caret at from
static void eraseFromInput(Element& input, u32 from, u32 to) {
	Array<char>& v = input.input_value;
	memmove(v.begin() + from, v.begin() + to, (u32)v.size() - to);
	v.resize((u32)v.size() - (to - from));
	input.setInputText(StringView(v.begin(), (u64)v.size()), from);
}

void Document::inputText(u32 input_index, StringView inserted) {
	insertIntoInput(m_elements[input_index], inserted);
}

void Document::inputKey(u32 input_index, os::Keycode key) {
	Element& input = m_elements[input_index];
	Array<char>& v = input.input_value;
	const StringView value = input.getText();
	const u32 caret = minimum(input.caret, (u32)v.size());
	switch (key) {
		case os::Keycode::LEFT: input.caret = utf8Prev(value, caret); break;
		case os::Keycode::RIGHT: input.caret = utf8Next(value, caret); break;
		case os::Keycode::HOME: input.caret = 0; break;
		case os::Keycode::END: input.caret = (u32)v.size(); break;
		case os::Keycode::BACKSPACE:
			if (caret > 0) eraseFromInput(input, utf8Prev(value, caret), caret);
			break;
		case os::Keycode::DEL:
			if (caret < (u32)v.size()) eraseFromInput(input, caret, utf8Next(value, caret));
			break;
		case os::Keycode::V: {
			if (!os::isKeyDown(os::Keycode::CTRL)) break;
			const char* clip = os::getClipboardText(m_allocator);
			if (!clip) break;
			// one line: control characters (new lines) are dropped
			Array<char> line(m_allocator);
			for (const char* c = clip; *c; ++c) {
				if ((u8)*c >= 32 && *c != 127) line.push(*c);
			}
			m_allocator.deallocate((void*)clip);
			if (!line.empty()) insertIntoInput(input, StringView(line.begin(), (u64)line.size()));
			break;
		}
		case os::Keycode::C:
			if (os::isKeyDown(os::Keycode::CTRL)) {
				Array<char> copy(m_allocator);
				copy.resize((u32)v.size() + 1);
				if (!v.empty()) memcpy(copy.begin(), v.begin(), (u32)v.size());
				copy[(u32)v.size()] = '\0';
				os::copyToClipboard(copy.begin());
			}
			break;
		default: break;
	}
}

void Element::setText(StringView v) {
	if (tag == Tag::INPUT) {
		setInputText(v, (u32)v.size());
		return;
	}
	InternString s = m_document.m_intern_table.intern(v);
	StringView stable_text = m_document.m_intern_table.resolve(s);
	upsertAttribute<AttributeName::TEXT>(*this, stable_text, AttributeSource::ELEMENT);
	text = stable_text;
	m_document.invalidateLayout();
}

void Element::setID(StringView value) {
	Document& doc = m_document;
	if (value == id) return;
	if (!value.empty()) {
		auto iter = doc.m_id_index.find(value);
		if (iter.isValid() && iter.value() != index) {
			logError("duplicate id '", value, "'");
			return;
		}
	}
	if (!id.empty()) doc.m_id_index.erase(id);
	// the index keys on the id's characters, the intern table keeps them alive
	id = value.empty() ? StringView() : doc.m_intern_table.resolve(doc.m_intern_table.intern(value));
	if (!id.empty()) doc.m_id_index.insert(id, index);
}

void Element::setOnClick(StringView value) {
	if (tag != Tag::BOX) {
		logError("attribute 'on-click' is allowed only on [box]");
		return;
	}
	InternString s = m_document.m_intern_table.intern(value);
	upsertAttribute<AttributeName::ON_CLICK>(*this, m_document.m_intern_table.resolve(s), AttributeSource::ELEMENT);
}

void Element::addClass(StringView classname) {
	if (classname.empty()) return;
	StaticString<256> tmp(".", classname);
	InternString class_id = m_document.m_intern_table.intern(tmp);
	if (hasClassId(classes, class_id)) return;
	classes.push(class_id);
	m_document.m_styles_dirty = true;
	m_document.invalidateLayout();
}

void Element::removeClass(StringView classname) {
	if (classname.empty()) return;
	StaticString<256> tmp(".", classname);
	InternString class_id = m_document.m_intern_table.intern(tmp);
	for (i32 i = 0; i < (i32)classes.size(); ++i) {
		if (classes[i] == class_id) {
			classes.erase(i);
			m_document.m_styles_dirty = true;
			m_document.invalidateLayout();
			return;
		}
	}
}

void Element::setWidth(StringView value) {
	ParsedUnit parsed;
	if (!parseUnit(value, parsed)) {
		logError("invalid value '", value, "' for attribute '", attributeNameToString(AttributeName::WIDTH), "'");
		return;
	}

	upsertAttribute<AttributeName::WIDTH>(*this, value, AttributeSource::ELEMENT);
	width_unit = parsed;
	m_document.invalidateLayout();
}

// element.opacity is the product of the inherited and local opacity and is otherwise only recomputed together with the stylesheets,
// so setOpacity refreshes it down the tree from the stored attributes instead of re-running the whole style pass
static void refreshOpacity(Document& doc, u32 element_index, float inherited) {
	Element& elem = doc.m_elements[element_index];
	float local = 1.0f;
	for (const Attribute& attr : elem.attributes) {
		if (attr.type == AttributeName::OPACITY) local = attr.opacity;
	}
	elem.opacity = minimum(1.0f, maximum(0.0f, inherited * local));
	for (u32 child : elem.children) refreshOpacity(doc, child, elem.opacity);
}

void Element::setOpacity(float value) {
	const float clamped = clamp(value, 0.f, 1.f);
	for (const Attribute& attr : attributes) {
		if (attr.type == AttributeName::OPACITY && attr.source == AttributeSource::ELEMENT) {
			if (attr.opacity == clamped) return;
			break;
		}
	}
	upsertAttribute<AttributeName::OPACITY>(*this, clamped, AttributeSource::ELEMENT);
	if (this == &m_document.m_root) {
		opacity = clamped;
		for (u32 idx : m_document.m_root.children) refreshOpacity(m_document, idx, opacity);
		return;
	}
	const u32 self_idx = u32(this - m_document.m_elements.begin());
	const float parent_opacity = parent >= 0 ? m_document.m_elements[parent].opacity : m_document.m_root.opacity;
	refreshOpacity(m_document, self_idx, parent_opacity);
}

// styles are applied lazily in computeLayout, so several calls in a frame cost one style pass
static void setFloatAttribute(Element& elem, AttributeName name, float value) {
	if (value != value || value < 0) {
		logError("invalid value ", value, " for attribute '", attributeNameToString(name), "'");
		return;
	}

	Attribute attr;
	attr.type = name;
	if (name == AttributeName::GROW) attr.grow = value;
	else attr.font_size = value;
	upsertAttribute(elem, attr, AttributeSource::ELEMENT);
	elem.m_document.m_styles_dirty = true;
	elem.m_document.invalidateLayout();
}

void Element::setFontSize(float value) { setFloatAttribute(*this, AttributeName::FONT_SIZE, value); }
void Element::setGrow(float value) { setFloatAttribute(*this, AttributeName::GROW, value); }

static void setUnitAttribute(Element& elem, AttributeName name, ParsedUnit unit) {
	Attribute attr;
	attr.type = name;
	attr.parsed_unit = unit;
	upsertAttribute(elem, attr, AttributeSource::ELEMENT);
	elem.m_document.invalidateLayout();
}

static void setPositionAttribute(Element& elem, AttributeName name, StringView value) {
	ParsedUnit unit;
	if (!parseUnit(value, unit)) {
		logError("invalid value '", value, "' for attribute '", attributeNameToString(name), "'");
		return;
	}
	setUnitAttribute(elem, name, unit);
}

void Element::setLeft(StringView value) { setPositionAttribute(*this, AttributeName::LEFT, value); }
void Element::setTop(StringView value) { setPositionAttribute(*this, AttributeName::TOP, value); }

// height and the pivots are applied by the style pass, so the computed unit is set right away
static void setSizeAttribute(Element& elem, AttributeName name, float value, Unit unit, ParsedUnit& computed) {
	if (value != value) {
		logError("invalid value NaN for attribute '", attributeNameToString(name), "'");
		return;
	}
	computed = {unit == Unit::FIT_CONTENT ? 0.f : value, unit};
	setUnitAttribute(elem, name, computed);
}

void Element::setHeight(float value, Unit unit) { setSizeAttribute(*this, AttributeName::HEIGHT, value, unit, height_unit); }
void Element::setPivotX(float value, Unit unit) { setSizeAttribute(*this, AttributeName::PIVOT_X, value, unit, pivot_x_unit); }
void Element::setPivotY(float value, Unit unit) { setSizeAttribute(*this, AttributeName::PIVOT_Y, value, unit, pivot_y_unit); }

// margins and paddings are read from the attributes by the layout
static void setSpacingAttribute(Element& elem, AttributeName name, float value, Unit unit) {
	if (value != value) {
		logError("invalid value NaN for attribute '", attributeNameToString(name), "'");
		return;
	}
	setUnitAttribute(elem, name, {unit == Unit::FIT_CONTENT ? 0.f : value, unit});
}

void Element::setMargin(float value, Unit unit) { setSpacingAttribute(*this, AttributeName::MARGIN, value, unit); }
void Element::setMarginTop(float value, Unit unit) { setSpacingAttribute(*this, AttributeName::MARGIN_TOP, value, unit); }
void Element::setMarginRight(float value, Unit unit) { setSpacingAttribute(*this, AttributeName::MARGIN_RIGHT, value, unit); }
void Element::setMarginBottom(float value, Unit unit) { setSpacingAttribute(*this, AttributeName::MARGIN_BOTTOM, value, unit); }
void Element::setMarginLeft(float value, Unit unit) { setSpacingAttribute(*this, AttributeName::MARGIN_LEFT, value, unit); }
void Element::setPadding(float value, Unit unit) { setSpacingAttribute(*this, AttributeName::PADDING, value, unit); }
void Element::setPaddingTop(float value, Unit unit) { setSpacingAttribute(*this, AttributeName::PADDING_TOP, value, unit); }
void Element::setPaddingRight(float value, Unit unit) { setSpacingAttribute(*this, AttributeName::PADDING_RIGHT, value, unit); }
void Element::setPaddingBottom(float value, Unit unit) { setSpacingAttribute(*this, AttributeName::PADDING_BOTTOM, value, unit); }
void Element::setPaddingLeft(float value, Unit unit) { setSpacingAttribute(*this, AttributeName::PADDING_LEFT, value, unit); }

static StringView findAttributeValue(const Element& elem, AttributeName name) {
	for (const Attribute& attr : elem.attributes) {
		if (attr.type == name) return attr.value;
	}
	return {};
}

// attribute values are views, so the string has to outlive the caller's buffer
static void setStringAttribute(Element& elem, AttributeName name, StringView value) {
	InternTable& table = elem.m_document.m_intern_table;
	Attribute attr;
	attr.type = name;
	attr.value = table.resolve(table.intern(value));
	upsertAttribute(elem, attr, AttributeSource::ELEMENT);
	elem.m_document.m_styles_dirty = true;
	elem.m_document.invalidateLayout();
}

void Element::setPosition(PositionMode value) {
	setStringAttribute(*this, AttributeName::POSITION, value == PositionMode::ABSOLUTE ? "absolute" : "relative");
}
void Element::setFont(StringView path) { setStringAttribute(*this, AttributeName::FONT, path); }
void Element::setSrc(StringView path) { setStringAttribute(*this, AttributeName::SRC, path); }
void Element::setPlaceholder(StringView value) { setStringAttribute(*this, AttributeName::PLACEHOLDER, value); }
StringView Element::getFont() const { return findAttributeValue(*this, AttributeName::FONT); }
StringView Element::getSrc() const { return findAttributeValue(*this, AttributeName::SRC); }
StringView Element::getPlaceholder() const { return findAttributeValue(*this, AttributeName::PLACEHOLDER); }

// color is inherited, so it needs the style pass; the background is not
void Element::setColor(Color value) {
	Attribute attr;
	attr.type = AttributeName::COLOR;
	attr.color = value;
	upsertAttribute(*this, attr, AttributeSource::ELEMENT);
	m_document.m_styles_dirty = true;
}

void Element::setBGColor(Color value) {
	Attribute attr;
	attr.type = AttributeName::BG_COLOR;
	attr.color = value;
	upsertAttribute(*this, attr, AttributeSource::ELEMENT);
	bg_color = value;
}

void Element::setClipping(bool value) {
	upsertAttribute<AttributeName::CLIPPING>(*this, value, AttributeSource::ELEMENT);
	clipping = value;
}

void Element::setWrap(bool value) {
	upsertAttribute<AttributeName::WRAP>(*this, value, AttributeSource::ELEMENT);
	m_document.m_styles_dirty = true;
	m_document.invalidateLayout();
}

void Element::setDirection(Direction value) {
	upsertAttribute<AttributeName::DIRECTION>(*this, value, AttributeSource::ELEMENT);
	m_document.m_styles_dirty = true;
	m_document.invalidateLayout();
}

void Element::setJustifyContent(JustifyContent value) {
	upsertAttribute<AttributeName::JUSTIFY_CONTENT>(*this, value, AttributeSource::ELEMENT);
	m_document.m_styles_dirty = true;
	m_document.invalidateLayout();
}

void Element::setAlignItems(AlignItems value) {
	upsertAttribute<AttributeName::ALIGN_ITEMS>(*this, value, AttributeSource::ELEMENT);
	m_document.m_styles_dirty = true;
	m_document.invalidateLayout();
}

void Element::setAlign(Align value) {
	upsertAttribute<AttributeName::ALIGN>(*this, value, AttributeSource::ELEMENT);
	m_document.m_styles_dirty = true;
	m_document.invalidateLayout();
}

bool Element::getVisible() const { return visible; }
float Element::getOpacity() const { return opacity; }
float Element::getFontSize() const { return font_size / m_document.m_scale; }
float Element::getGrow() const { return grow; }
Color Element::getColor() const { return color; }
Color Element::getBGColor() const { return bg_color; }
bool Element::getClipping() const { return clipping; }
bool Element::getWrap() const { return wrap; }
Direction Element::getDirection() const { return direction; }
JustifyContent Element::getJustifyContent() const { return justify_content; }
AlignItems Element::getAlignItems() const { return align_items; }
Align Element::getAlign() const { return text_align; }
float Element::getLeft() const { return left / m_document.m_scale; }
float Element::getTop() const { return top / m_document.m_scale; }
float Element::getMarginTop() const { return margins.top / m_document.m_scale; }
float Element::getMarginRight() const { return margins.right / m_document.m_scale; }
float Element::getMarginBottom() const { return margins.bottom / m_document.m_scale; }
float Element::getMarginLeft() const { return margins.left / m_document.m_scale; }
float Element::getPaddingTop() const { return paddings.top / m_document.m_scale; }
float Element::getPaddingRight() const { return paddings.right / m_document.m_scale; }
float Element::getPaddingBottom() const { return paddings.bottom / m_document.m_scale; }
float Element::getPaddingLeft() const { return paddings.left / m_document.m_scale; }

float Element::getCenterX() const {
	return (position.x + size.x * 0.5f - (position_mode == PositionMode::RELATIVE ? left : 0.f)) / m_document.m_scale;
}

float Element::getCenterY() const {
	return (position.y + size.y * 0.5f - (position_mode == PositionMode::RELATIVE ? top : 0.f)) / m_document.m_scale;
}

float Element::getWidth() const { return size.x / m_document.m_scale; }
float Element::getHeight() const { return size.y / m_document.m_scale; }

static float computeAbsoluteSize(const ParsedUnit& unit, float parent_size, float font_size, float dpi_scale) {
	switch (unit.unit) {
		case Unit::PIXELS: return unit.value * dpi_scale;
		case Unit::PERCENT: return unit.value / 100.0f * parent_size;
		case Unit::EM: return unit.value * font_size;
		case Unit::FIT_CONTENT: return 0.0f; // TODO
		default: return unit.value;
	}
}

static u32 offsetInlineRun(Document& doc, Element& parent, u32 first_span_idx, float x, float y) {
	u32 count = 0;
	for (i32 i = first_span_idx; i < parent.children.size(); ++i) {
		u32 child_idx = parent.children[i];
		Element& child = doc.m_elements[child_idx];
		switch (child.tag) {
			default: return count;
			case Tag::IMAGE:
				if (child.lines.empty()) {
					child.position.x += x;
					child.position.y += y;
				}
				else {
					child.position.x = child.lines[0].pos.x + x;
					child.position.y = child.lines[0].pos.y + y;
				}
				++count;
				break;
			case Tag::BR:
			case Tag::SPAN: {
				if (child.lines.empty()) {
					child.position.x = x;
					child.position.y = y;
				}
				else {
					for (SpanLine& line : child.lines) {
						line.pos.x += x;
						line.pos.y += y;
					}
					child.position = child.lines[0].pos;
				}
				++count;
				break;
			}
		}
	}
	return count;
}

// Positions child elements within their parent container based on layout direction and margins.
// For row direction, children are laid out horizontally; for column, vertically.
// Margins between adjacent children collapse to the maximum value.
struct BoxRow {
	i32 to;
	float free_width;
	float height;
	i32 flow_count;
};

// Share row breaks between fit-content measurement and child placement.
static BoxRow measureBoxRow(Document& doc, const Element& parent, i32 from) {
	BoxRow row;
	row.free_width = parent.size.x - parent.paddings.right - parent.paddings.left;
	row.height = 0;
	row.flow_count = 0;
	float prev_margin = 0;
	for (row.to = from; row.to < parent.children.size(); ++row.to) {
		const Element& child = doc.m_elements[parent.children[row.to]];
		if (child.position_mode == PositionMode::ABSOLUTE || !child.visible) continue;
		const float width = child.size.x + maximum(prev_margin, child.margins.left);
		if ((parent.wrap && row.free_width < width + child.margins.right) || isInlineTag(child.tag)) break;
		row.height = maximum(row.height, child.size.y + child.margins.top + child.margins.bottom);
		row.free_width -= width;
		prev_margin = child.margins.right;
		++row.flow_count;
	}
	row.free_width -= prev_margin;
	return row;
}

static void layoutChildrenHorizontal(Document& doc, Element& parent) {
	float start_x = parent.position.x + parent.paddings.left;
	float y = parent.position.y + parent.paddings.top;

	for (u32 i = 0, n = parent.children.size(); i < n; ++i) {
		u32 child_idx = parent.children[i];
		Element& child = doc.m_elements[child_idx];
		if (child.position_mode == PositionMode::ABSOLUTE) continue;
		if (!child.visible) continue;

		if (isInlineTag(doc.m_elements[child_idx].tag)) {
			// inline runs
			i += offsetInlineRun(doc, parent, i, start_x, y) - 1;
			y += child.size.y;
		}
		else { // boxes
			const BoxRow row = measureBoxRow(doc, parent, i);
			if (row.flow_count == 0) continue;
			float x = start_x;
			float space = 0;
			switch (parent.justify_content) {
				case JustifyContent::END: x += row.free_width; break;
				case JustifyContent::CENTER: x += row.free_width / 2; break;
				case JustifyContent::SPACE_BETWEEN:
					if (row.flow_count > 1) space = row.free_width / (row.flow_count - 1);
					break;
				case JustifyContent::SPACE_AROUND: 
					space = row.free_width / (row.flow_count + 1);
					x += space;
					break;
				default: break;
			}

			float prev_margin = 0;
			for (i32 j = i; j < row.to; ++j) {
				Element& row_child = doc.m_elements[parent.children[j]];
				if (row_child.position_mode == PositionMode::ABSOLUTE || !row_child.visible) continue;   // as in measureBoxRow
				row_child.position.x = x + maximum(prev_margin, row_child.margins.left);
				row_child.position.y = y + row_child.margins.top;
				switch (parent.align_items) {
					case AlignItems::START: break;
					case AlignItems::END: row_child.position.y = y + row.height - row_child.size.y - row_child.margins.bottom; break;
					case AlignItems::CENTER: row_child.position.y = y + (row.height - row_child.size.y) / 2; break;
					case AlignItems::STRETCH: row_child.size.y = row.height - row_child.margins.top - row_child.margins.bottom; break;
				}
				prev_margin = row_child.margins.right;
				x = row_child.position.x + row_child.size.x + space;
			}
			
			y += row.height;
			i = row.to - 1;
		}
	}
}

static void layoutChildrenVertical(Document& doc, Element& parent) {
	float x = parent.position.x + parent.paddings.left;
	float available_w = parent.size.x - parent.paddings.right - parent.paddings.left;

	// First, compute total height used
	float total_height = 0;
	u32 flow_count = 0;
	float prev_margin = 0;
	for (u32 i = 0, n = parent.children.size(); i < n; ++i) {
		u32 child_idx = parent.children[i];
		Element& child = doc.m_elements[child_idx];
		if (child.position_mode == PositionMode::ABSOLUTE) continue;
		if (!child.visible) continue;

		if (isInlineTag(child.tag)) {
			total_height += child.size.y + prev_margin;
			prev_margin = 0;
			++flow_count;
			while (i < n && isInlineTag(doc.m_elements[parent.children[i]].tag)) {
				++i;
			}
			--i;
		}
		else {
			total_height += child.size.y + maximum(prev_margin, child.margins.top);
			prev_margin = child.margins.bottom;
			++flow_count;
		}
	}
	total_height += prev_margin; // add the last bottom margin

	float available_h = parent.size.y - parent.paddings.top - parent.paddings.bottom;
	float remaining = available_h - total_height;

	// Apply justify_content
	float start_y = parent.position.y + parent.paddings.top;
	float space = 0;
	switch (parent.justify_content) {
		case JustifyContent::START: break;
		case JustifyContent::END: start_y += remaining; break;
		case JustifyContent::CENTER: start_y += remaining / 2; break;
		case JustifyContent::SPACE_BETWEEN:
			if (flow_count > 1) space = remaining / (flow_count - 1);
			break;
		case JustifyContent::SPACE_AROUND:
			space = remaining / (flow_count + 1);
			start_y += space;
			break;
		default: break;
	}

	// Now position the children
	float y = start_y;
	prev_margin = 0;
	for (u32 i = 0, n = parent.children.size(); i < n; ++i) {
		u32 child_idx = parent.children[i];
		Element& child = doc.m_elements[child_idx];
		if (child.position_mode == PositionMode::ABSOLUTE || !child.visible) continue;   // as in the measuring loop above
		if (isInlineTag(child.tag)) {
			i += offsetInlineRun(doc, parent, i, x + prev_margin, y) - 1;
			y += child.size.y + space;
		}
		else {
			child.position.y = y + maximum(prev_margin, child.margins.top);

			// Apply align-items for horizontal positioning
			switch (parent.align_items) {
				case AlignItems::START:
					child.position.x = x + child.margins.left;
					break;
				case AlignItems::END:
					child.position.x = parent.position.x + parent.size.x - parent.paddings.right - child.size.x - child.margins.right;
					break;
				case AlignItems::CENTER:
					child.position.x = x + (available_w - child.size.x) / 2;
					break;
				case AlignItems::STRETCH:
					child.position.x = x + child.margins.left;
					break;
			}

			prev_margin = child.margins.bottom;
			y = child.position.y + child.size.y + space;
			for (SpanLine& line : child.lines) {
				line.pos.x += child.position.x;
				line.pos.y += child.position.y;
			}
		}
	}
}

// Positions child elements within their parent container based on layout direction and margins.
// For row direction, children are laid out horizontally; for column, vertically.
// Margins between adjacent children collapse to the maximum value.
static void layoutChildren(Document& doc, Element& parent) {
	if (!parent.visible) return;
	if (parent.position_mode == PositionMode::RELATIVE) {
		parent.position.x += parent.left;
		parent.position.y += parent.top;
	}
	
	if (parent.direction == Direction::ROW) layoutChildrenHorizontal(doc, parent);
	else layoutChildrenVertical(doc, parent);

	for (u32 child_idx : parent.children) {
		Element& child = doc.m_elements[child_idx];
		if (child.position_mode == PositionMode::ABSOLUTE) {
			const float pivot_x = computeAbsoluteSize(child.pivot_x_unit, child.size.x, child.font_size, doc.m_scale);
			const float pivot_y = computeAbsoluteSize(child.pivot_y_unit, child.size.y, child.font_size, doc.m_scale);
			child.position.x = parent.position.x + child.left - pivot_x;
			child.position.y = parent.position.y + child.top - pivot_y;
		}
		layoutChildren(doc, child);
	}
}

struct ParentContext {
	// inheritable
	float font_size = 12;
	float font_scale = 1;
	StringView font;
	Color color = Color::BLACK;
	Align align = Align::LEFT;
	JustifyContent justify = JustifyContent::START;
	float opacity = 1.0f;
	// not inheritable
	Vec2 size;
	Vec2 content_size;
};

// distribute grow and compute %-based widths
static void computeParentRelativeWidth(Document& doc, Element& elem) {
	if (!elem.visible) return;
	if (elem.children.empty()) return;

	if (elem.direction == Direction::ROW) {
		float sum_grow = 0;
		float remaining_w = elem.size.x - elem.paddings.right - elem.paddings.left;
		float prev_margin = 0;
		for (u32 child_idx : elem.children) {
			const Element& child = doc.m_elements[child_idx];
			if (child.position_mode == PositionMode::ABSOLUTE || !child.visible) continue;
			sum_grow += child.grow;
			remaining_w -= child.size.x + maximum(prev_margin, child.margins.left);
			prev_margin = child.margins.right;
		
		}
		remaining_w -= prev_margin;

		if (sum_grow > 0) {
			if (remaining_w > 0) {
				for (u32 child_idx : elem.children) {
					Element& child = doc.m_elements[child_idx];
					if (child.position_mode == PositionMode::ABSOLUTE || !child.visible) continue;
					if (child.grow > 0) {
						child.size.x += remaining_w * child.grow / sum_grow;
					}
				}
			}
		}
	} else if (elem.direction == Direction::COLUMN && elem.align_items == AlignItems::STRETCH) {
		// In column direction, cross axis is width. Stretch children to fill parent's content width.
		float content_w = elem.size.x - elem.paddings.right - elem.paddings.left;
		for (u32 child_idx : elem.children) {
			Element& child = doc.m_elements[child_idx];
			if (child.position_mode == PositionMode::ABSOLUTE) continue;
			if (isInlineTag(child.tag)) continue;
			if (child.width_unit.unit == Unit::FIT_CONTENT) {
				child.size.x = maximum(0.0f, content_w - child.margins.right - child.margins.left);
			}
		}
	}

	for (u32 child_idx : elem.children) {
		Element& child = doc.m_elements[child_idx];
		if (!child.visible) continue;   // a hidden element takes no size, and its children are not laid out
		if (child.width_unit.unit == Unit::PERCENT) {
			if (elem.width_unit.unit == Unit::FIT_CONTENT) {
				logError("Element with fit-content width has child with percent width");
			}
			const float reference_width = child.position_mode == PositionMode::ABSOLUTE ? elem.size.x : maximum(0.0f, elem.size.x - elem.paddings.left - elem.paddings.right);
			child.size.x = computeAbsoluteSize(child.width_unit, reference_width, child.font_size, doc.m_scale);
		}
		computeParentRelativeWidth(doc, doc.m_elements[child_idx]);
	}
}

// compute heights of inline run starting at child_idx
static float computeInlineRunHeight(Document& doc, Element& element, i32 child_idx) {
	// TODO images
	// hidden elements have no lines, the run ends at its last visible element
	i32 end_idx = child_idx;
	for (i32 i = child_idx; i < element.children.size(); ++i) {
		const Element& e = doc.m_elements[element.children[i]];
		if (!isInlineTag(e.tag)) break;
		if (e.visible) end_idx = i + 1;
	}
	if (end_idx == child_idx) return 0;

	const Element& last = doc.m_elements[element.children[end_idx - 1]];
	if (last.lines.empty()) {
		return doc.m_font_manager->getHeight(last.getFontHandle());
	}
	const SpanLine& last_line = last.lines.last();

	float asc = doc.m_font_manager->getAscender(last.getFontHandle());
	float height = doc.m_font_manager->getHeight(last.getFontHandle());
	return last_line.pos.y - asc + height;
}


static void computeFitContentHeights(Document& doc, Element& elem) {
	if (!elem.visible) return;

	for (u32 child_idx : elem.children) {
		computeFitContentHeights(doc, doc.m_elements[child_idx]);
	}
	
	if (elem.height_unit.unit == Unit::FIT_CONTENT && !isInlineTag(elem.tag)) {
		if (elem.direction == Direction::ROW && elem.wrap) {
			float height = 0;
			for (u32 i = 0, n = elem.children.size(); i < n; ++i) {
				const Element& child = doc.m_elements[elem.children[i]];
				if (child.position_mode == PositionMode::ABSOLUTE || !child.visible) continue;
				if (isInlineTag(child.tag)) {
					height += computeInlineRunHeight(doc, elem, i);
					while (i + 1 < n && isInlineTag(doc.m_elements[elem.children[i + 1]].tag)) ++i;
				} else {
					const BoxRow row = measureBoxRow(doc, elem, i);
					if (row.flow_count == 0) continue;
					height += row.height;
					i = row.to - 1;
				}
			}
			elem.size.y = height + elem.paddings.top + elem.paddings.bottom;
		} else if (elem.direction == Direction::ROW) {
			float max_height = 0;
			for (u32 child_idx : elem.children) {
				Element& child = doc.m_elements[child_idx];
				// absolute children do not take part in the layout of their parent, as in the width pass
				if (child.position_mode == PositionMode::ABSOLUTE || !child.visible) continue;
				float child_height = child.size.y + child.margins.top + child.margins.bottom;
				if (child_height > max_height) max_height = child_height;
			}
			elem.size.y = max_height + elem.paddings.top + elem.paddings.bottom;
		} else {
			float sum_height = 0;
			for (u32 i = 0, n = elem.children.size(); i < n; ++i) {
				Element& child = doc.m_elements[elem.children[i]];
				if (child.position_mode == PositionMode::ABSOLUTE || !child.visible) continue;   // not part of the flow, as in the width pass
				if (isInlineTag(child.tag)) {
					sum_height += computeInlineRunHeight(doc, elem, i);
					++i;
					// skip inline run
					while (i < n && isInlineTag(doc.m_elements[elem.children[i]].tag)) ++i;
					--i;
				} else {
					sum_height += child.size.y + child.margins.top + child.margins.bottom;
				}
			}
			elem.size.y = sum_height + elem.paddings.top + elem.paddings.bottom;
		}
	}
}

static void computeParentRelativeHeights(Document& doc, Element& elem) {
	if (!elem.visible) return;
	if (elem.direction == Direction::COLUMN) {
		float sum_grow = 0;
		float remaining_h = elem.size.y - elem.paddings.top - elem.paddings.bottom;
		float prev_margin = 0;
		for (u32 child_idx : elem.children) {
			const Element& child = doc.m_elements[child_idx];
			if (child.position_mode == PositionMode::ABSOLUTE || !child.visible) continue;
			sum_grow += child.grow;
			remaining_h -= child.size.y + maximum(prev_margin, child.margins.top);
			prev_margin = child.margins.bottom;
		}
		remaining_h -= prev_margin;

		if (sum_grow > 0 && remaining_h > 0) {
			for (u32 child_idx : elem.children) {
				Element& child = doc.m_elements[child_idx];
				if (child.position_mode == PositionMode::ABSOLUTE || !child.visible) continue;
				if (child.grow > 0) {
					child.size.y += remaining_h * child.grow / sum_grow;
				}
			}
		}
	}

	for (u32 child_idx : elem.children) {
		Element& child = doc.m_elements[child_idx];
		if (!child.visible) continue;
		if (child.height_unit.unit == Unit::PERCENT) {
			const float reference_height = child.position_mode == PositionMode::ABSOLUTE ? elem.size.y : maximum(0.0f, elem.size.y - elem.paddings.top - elem.paddings.bottom);
			child.size.y = computeAbsoluteSize(child.height_unit, reference_height, child.font_size, doc.m_scale);
		}
		computeParentRelativeHeights(doc, child);
	}
}

static void computeBaseSizes(Document& doc, Element& elem, const ParentContext& parent) {
	elem.left = elem.top = 0;
	elem.position = Vec2(0, 0);
	elem.size = Vec2(0, 0);
	memset(&elem.margins, 0, sizeof(elem.margins));
	memset(&elem.paddings, 0, sizeof(elem.paddings));
	if (!elem.visible) return;

	ParentContext ctx = parent;
	ctx.size = Vec2(0);

	ParsedUnit margin_x_unit[2] = {{0, Unit::PIXELS}, {0, Unit::PIXELS}};
	ParsedUnit margin_y_unit[2] = {{0, Unit::PIXELS}, {0, Unit::PIXELS}};
	ParsedUnit padding_x_unit[2] = {{0, Unit::PIXELS}, {0, Unit::PIXELS}};
	ParsedUnit padding_y_unit[2] = {{0, Unit::PIXELS}, {0, Unit::PIXELS}};
	ParsedUnit left_unit = {0, Unit::PIXELS};
	ParsedUnit top_unit = {0, Unit::PIXELS};

	for (const Attribute& attr : elem.attributes) {
		switch (attr.type) {
			case AttributeName::FONT: ctx.font = attr.value; break;
			case AttributeName::PADDING:
				padding_x_unit[0] = padding_x_unit[1] = attr.parsed_unit;
				padding_y_unit[0] = padding_y_unit[1] = attr.parsed_unit;
				break;
			case AttributeName::MARGIN:
				margin_x_unit[0] = margin_x_unit[1] = attr.parsed_unit;
				margin_y_unit[0] = margin_y_unit[1] = attr.parsed_unit;
				break;
			case AttributeName::PADDING_LEFT: padding_x_unit[0] = attr.parsed_unit; break;
			case AttributeName::PADDING_RIGHT: padding_x_unit[1] = attr.parsed_unit; break;
			case AttributeName::MARGIN_LEFT: margin_x_unit[0] = attr.parsed_unit; break;
			case AttributeName::MARGIN_RIGHT: margin_x_unit[1] = attr.parsed_unit; break;
			case AttributeName::PADDING_TOP: padding_y_unit[0] = attr.parsed_unit; break;
			case AttributeName::PADDING_BOTTOM: padding_y_unit[1] = attr.parsed_unit; break;
			case AttributeName::MARGIN_TOP: margin_y_unit[0] = attr.parsed_unit; break;
			case AttributeName::MARGIN_BOTTOM: margin_y_unit[1] = attr.parsed_unit; break;
			case AttributeName::LEFT: left_unit = attr.parsed_unit; break;
			case AttributeName::TOP: top_unit = attr.parsed_unit; break;
			case AttributeName::POSITION: {
				PositionAnchor horizontal;
				PositionAnchor vertical;
				if (parsePositionPreset(attr.value, horizontal, vertical)) {
					left_unit = toAnchorUnit(horizontal);
					top_unit = toAnchorUnit(vertical);
				}
				break;
			}
			default: break;
		}
	}

	if (elem.tag == Tag::BR) return;
	if (elem.tag == Tag::SPAN) {
		if (doc.m_font_manager && elem.getFontHandle() && !elem.text.empty()) {
			elem.size = doc.m_font_manager->measureTextA(elem.getFontHandle(), elem.text);
		}
		return;
	}

	if (elem.width_unit.unit != Unit::FIT_CONTENT) {
		elem.size.x = computeAbsoluteSize(elem.width_unit, elem.position_mode == PositionMode::ABSOLUTE ? parent.size.x : parent.content_size.x, elem.font_size, doc.m_scale);
	}
	if (elem.height_unit.unit != Unit::FIT_CONTENT) {
		elem.size.y = computeAbsoluteSize(elem.height_unit, elem.position_mode == PositionMode::ABSOLUTE ? parent.size.y : parent.content_size.y, elem.font_size, doc.m_scale);
	}
	elem.margins.left = computeAbsoluteSize(margin_x_unit[0], parent.content_size.x, elem.font_size, doc.m_scale);
	elem.margins.right = computeAbsoluteSize(margin_x_unit[1], parent.content_size.x, elem.font_size, doc.m_scale);
	elem.margins.top = computeAbsoluteSize(margin_y_unit[0], parent.content_size.y, elem.font_size, doc.m_scale);
	elem.margins.bottom = computeAbsoluteSize(margin_y_unit[1], parent.content_size.y, elem.font_size, doc.m_scale);
	elem.paddings.left = computeAbsoluteSize(padding_x_unit[0], parent.content_size.x, elem.font_size, doc.m_scale);
	elem.paddings.right = computeAbsoluteSize(padding_x_unit[1], parent.content_size.x, elem.font_size, doc.m_scale);
	elem.paddings.top = computeAbsoluteSize(padding_y_unit[0], parent.content_size.y, elem.font_size, doc.m_scale);
	elem.paddings.bottom = computeAbsoluteSize(padding_y_unit[1], parent.content_size.y, elem.font_size, doc.m_scale);
	elem.left = computeAbsoluteSize(left_unit, parent.size.x, elem.font_size, doc.m_scale);
	elem.top = computeAbsoluteSize(top_unit, parent.size.y, elem.font_size, doc.m_scale);

	ctx.size = elem.size;
	ctx.content_size = elem.size - Vec2(elem.paddings.left + elem.paddings.right, elem.paddings.top + elem.paddings.bottom);
	for (u32 child_idx : elem.children) {
		computeBaseSizes(doc, doc.m_elements[child_idx], ctx);
	}

	// bottom-up size computation	
	// fit-content
	bool is_row = elem.direction == Direction::ROW;
	if (elem.width_unit.unit == Unit::FIT_CONTENT) {
		if (elem.tag == Tag::IMAGE) {
			const auto image_handle = elem.getImageHandle();
			if (doc.m_image_manager && image_handle && doc.m_image_manager->isReady(image_handle)) {
				const Vec2 intrinsic_size = doc.m_image_manager->getIntrinsicSize(image_handle);
				if (elem.height_unit.unit != Unit::FIT_CONTENT && intrinsic_size.y > 0) {
					elem.size.x = elem.size.y * intrinsic_size.x / intrinsic_size.y;
				}
				else {
					elem.size.x = intrinsic_size.x;
				}
			}
		}
		else if (is_row) {
			// In row direction, width is sum of child widths plus margins. Margins between adjacent children collapse to the
			// maximum value, as in measureBoxRow and the placement pass; absolute and hidden children take no space.
			float sum_width = 0;
			float prev_margin = 0;
			for (u32 child_idx : elem.children) {
				const Element& child = doc.m_elements[child_idx];
				if (child.position_mode == PositionMode::ABSOLUTE || !child.visible) continue;
				sum_width += child.size.x + maximum(prev_margin, child.margins.left);
				prev_margin = child.margins.right;
			}
			sum_width += prev_margin;
			elem.size.x = sum_width + elem.paddings.right + elem.paddings.left;
		} else {
			// In column direction, width is max of child widths plus margins
			float max_width = 0;
			for (u32 i = 0, n = elem.children.size(); i < n; ++i) {
				u32 child_idx = elem.children[i];
				Element& child = doc.m_elements[child_idx];
				float child_width;
				if (isInlineTag(child.tag)) {
					// TODO margins
					child_width = 0;
					while (i < n && isInlineTag(doc.m_elements[elem.children[i]].tag)) {
						child_width += doc.m_elements[elem.children[i]].size.x;
						++i;
					}
					--i;
				}
				else {
					 child_width = child.size.x + child.margins.right + child.margins.left;
				}
				if (child_width > max_width) max_width = child_width;
			}
			elem.size.x = max_width + elem.paddings.right + elem.paddings.left;
		}
	}

	if (elem.height_unit.unit == Unit::FIT_CONTENT && elem.tag == Tag::IMAGE) {
		const auto image_handle = elem.getImageHandle();
		if (doc.m_image_manager && image_handle && doc.m_image_manager->isReady(image_handle)) {
			const Vec2 intrinsic_size = doc.m_image_manager->getIntrinsicSize(image_handle);
			if (elem.width_unit.unit != Unit::FIT_CONTENT && intrinsic_size.x > 0) {
				elem.size.y = elem.size.x * intrinsic_size.y / intrinsic_size.x;
			}
			else {
				elem.size.y = intrinsic_size.y;
			}
		}
	}
}

void Stylesheet::buildIndex() {
	m_class_index.clear();
	for (u32 rule_idx = 0; rule_idx < (u32)m_rules.size(); ++rule_idx) {
		const StyleRule& rule = m_rules[rule_idx];
		for (InternString class_id : rule.classes) {
			auto iter = m_class_index.find(class_id);
			if (iter.isValid()) {
				iter.value().push(rule_idx);
			} else {
				Array<u32> indices(m_allocator);
				indices.push(rule_idx);
				m_class_index.insert(class_id, indices.move());
			}
		}
	}
}

static void applyStylesheet(Document& doc, u32 element_index, const ParentContext& parent) {
	Element& elem = doc.m_elements[element_index];
	StackArray<u32, 32> candidates(doc.m_allocator);

	for (InternString class_id : elem.classes) {
		auto iter = doc.m_stylesheet.m_class_index.find(class_id);
		if (iter.isValid()) {
			for (u32 rule_idx : iter.value()) {
				bool already_added = false;
				for (u32 existing : candidates) {
					if (existing == rule_idx) {
						already_added = true;
						break;
					}
				}
				if (!already_added) {
					candidates.push(rule_idx);
				}
			}
		}
	}

	for (u32 rule_idx : candidates) {
		const StyleRule& rule = doc.m_stylesheet.m_rules[rule_idx];
		if (rule.classes.empty()) continue;

		bool match = true;
		for (InternString cid : rule.classes) {
			if (!hasClassId(elem.classes, cid)) {
				match = false;
				break;
			}
		}

		if (match) {
			for (const Attribute& attr : rule.attributes) {
				upsertAttribute(elem, attr, AttributeSource::STYLESHEET);
			}
		}
	}

	ParentContext ctx = parent;
	float local_opacity = 1.0f;
	elem.clipping = false;
	for (const Attribute& attr : elem.attributes) {
		switch (attr.type) {
			case AttributeName::POSITION: {
				PositionAnchor horizontal;
				PositionAnchor vertical;
				if (attr.value == "absolute") {
					elem.position_mode = PositionMode::ABSOLUTE;
				}
				else if (parsePositionPreset(attr.value, horizontal, vertical)) {
					elem.position_mode = PositionMode::ABSOLUTE;
					elem.pivot_x_unit = toAnchorUnit(horizontal);
					elem.pivot_y_unit = toAnchorUnit(vertical);
				}
				else {
					elem.position_mode = PositionMode::RELATIVE;
				}
				break;
			}
			case AttributeName::PIVOT_X: elem.pivot_x_unit = attr.parsed_unit; break;
			case AttributeName::PIVOT_Y: elem.pivot_y_unit = attr.parsed_unit; break;
			case AttributeName::WIDTH: elem.width_unit = attr.parsed_unit; break;
			case AttributeName::HEIGHT: elem.height_unit = attr.parsed_unit; break;
			case AttributeName::GROW: elem.grow = attr.grow; break;
			case AttributeName::DIRECTION: {
				elem.direction = attr.direction;
				break;
			}
			case AttributeName::VISIBLE: elem.visible = attr.visible; break;
			case AttributeName::ALIGN: ctx.align = attr.align; break;
			case AttributeName::COLOR:
				elem.color = attr.color;
				ctx.color = elem.color;
				break;
			case AttributeName::OPACITY: local_opacity = attr.opacity; break;
			case AttributeName::CLIPPING: elem.clipping = attr.clip; break;
			case AttributeName::BG_COLOR: elem.bg_color = attr.color; break;
			case AttributeName::TEXT: elem.text = attr.value; break;
			case AttributeName::JUSTIFY_CONTENT: elem.justify_content = attr.justify; break;
			case AttributeName::ALIGN_ITEMS: elem.align_items = attr.align_items; break;
			case AttributeName::FONT_SIZE: ctx.font_size = attr.font_size * doc.m_scale; break;
			case AttributeName::WRAP: elem.wrap = attr.wrap; break;
			default: break; // TODO remove the default case
		}
	}
	elem.font_size = ctx.font_size;
	elem.color = ctx.color;
	elem.text_align = ctx.align;
	elem.opacity = minimum(1.0f, maximum(0.0f, ctx.opacity * local_opacity));
	ctx.opacity = elem.opacity;

	for (u32 child_idx : elem.children) {
		applyStylesheet(doc, child_idx, ctx);
	}
}

struct WordWrap {
	enum Overflow {
		NO,
		SPACE,
		MIDWORD
	};
	StringView text;
	float width;
	Overflow overflow;
};

struct RowLine { Element* child; SpanLine* line; };

static float layoutRowVertical(Document& doc, Element& parent, StackArray<RowLine, 32>& row_lines, float row_y_pos) {
    if (row_lines.empty()) return 0;

    // baseline align
    float baseline = 0, desc = 0;
	for (RowLine& rl : row_lines) {
        if (rl.child->tag == Tag::IMAGE) {
            baseline = maximum(baseline, rl.child->size.y);
        }
        else {
            float asc = doc.m_font_manager->getAscender(rl.child->getFontHandle());
            float height = doc.m_font_manager->getHeight(rl.child->getFontHandle());
            baseline = maximum(baseline, asc);
			desc = maximum(desc, height - asc);
        }
    }
    for (RowLine& rl : row_lines) {
        if (rl.child->tag == Tag::IMAGE) {
            rl.line->pos.y = row_y_pos + baseline - rl.child->size.y;
        }
        else {
            rl.line->pos.y = row_y_pos + baseline;
        }
    }

	// horizontal align
    if (parent.text_align != Align::LEFT) {
        float min_x = FLT_MAX, max_x = -FLT_MAX;
        for (RowLine& rl : row_lines) {
            min_x = minimum(min_x, rl.line->pos.x);
            max_x = maximum(max_x, rl.line->pos.x + rl.line->width);
        }
        if (min_x <= max_x) {
            float used = max_x - min_x;
            float avail = parent.size.x - parent.paddings.right - parent.paddings.left;
            float shift = 0;
            switch (parent.text_align) {
                case Align::LEFT: break;
                case Align::CENTER: shift = (avail - used) * 0.5f - min_x; break;
                case Align::RIGHT: shift = avail - used - min_x; break;
            }
            if (shift != 0) {
                for (RowLine& rl : row_lines) {
                    rl.line->pos.x += shift;
                }
            }
        }
    }
	row_lines.clear();
    return baseline + desc;
}

static StringView trimLeadingWhitespace(StringView text) {
	while (!text.empty() && isWhitespace(text[0])) {
		text.removePrefix(1);
	}
	return text;
}

// word wrapping and line breaking based on the parent's width and wrap setting.
static void wrapInlineRun(Document& doc, Element& parent, i32 start_span_idx, i32 end_span_idx) {
	float x = 0;
	const float content_width = parent.size.x - parent.paddings.left - parent.paddings.right;
	if (content_width <= 0) return;
	bool wrap_enabled = parent.wrap && parent.size.x > 0;
	// First pass: wrap width
	bool is_prev_space = false;
	for (i32 child_idx = start_span_idx; child_idx < end_span_idx; ++child_idx) {
		Element& child = doc.m_elements[parent.children[child_idx]];
		child.lines.clear();
		if (!child.visible) continue;

		if (child.tag == Tag::BR) {
			// an empty line at the end of the current row, or a row of its own (blank line) if nothing is on it yet
			SpanLine& line = child.lines.emplace();
			line.text = StringView();
			line.pos.x = x;
			line.pos.y = 0;
			line.width = 0;
			is_prev_space = false;
			x = 0;
			continue;
		}

		if (child.tag == Tag::IMAGE) {
			if (wrap_enabled && x > 0 && child.size.x > content_width - x) {
				x = 0;
			}
			SpanLine& line = child.lines.emplace();
			line.text = StringView();
			line.pos.x = x;
			line.pos.y = 0;
			line.width = child.size.x;
			x += child.size.x;
			is_prev_space = false;
			continue;
		}

		Element& span = child;
		if (!span.getFontHandle() || span.text.empty()) continue;

		StringView space(" ", 1);
		const float space_w = doc.m_font_manager->measureTextA(span.getFontHandle(), space).x;

		StringView text = span.text;
		if (wrap_enabled) {
			SpanLine* line = nullptr;
			while (!text.empty()) {
				is_prev_space = is_prev_space || isWhitespace(*text.data);
				SplitWord split = doc.m_font_manager->splitFirstWord(span.getFontHandle(), text);
				if (split.head.empty()) {
					// this should only be possible if text ends with whitespaces
					ASSERT(split.tail.empty());
					is_prev_space = true;
					break;
				}
				// we wrap
				if ((is_prev_space ? space_w : 0) + split.head_width > content_width - x) {
					line = &span.lines.emplace();
					line->text = split.head;
					line->pos.x = 0;
					line->width = split.head_width;
					x = split.head_width;
				}
				// we fit
				else {
					if (is_prev_space) {
						x += space_w;
						if (line) {
							line->width += space_w;
						}
					}
					if (!line) {
						line = &span.lines.emplace();
						line->text.data = split.head.data;
						line->width = 0;
						line->pos.x = x;
					}
					
					line->text.length = split.head.end() - line->text.data;
					line->width += split.head_width;
					x += split.head_width;
				}
				text = split.tail;
				if (text.empty()) is_prev_space = false;
			}
		} else {
			SpanLine& line = span.lines.emplace();
			line.text = text;
			line.pos.x = x;
			line.pos.y = 0;
			line.width = span.size.x;
			x += line.width;
		}
	}
	
	// Second pass: Group SpanLines into rows and layout each row
	float row_y = 0;
	StackArray<RowLine, 32> row_lines(doc.m_allocator);
	float prev_x = -1;
	for (i32 child_idx = start_span_idx; child_idx < end_span_idx; ++child_idx) {
		Element& child = doc.m_elements[parent.children[child_idx]];
		if (child.tag != Tag::IMAGE) {
			child.size.y = 0;
		}
		for (SpanLine& line : child.lines) {
			bool is_new_row = line.pos.x <= prev_x;
			if (is_new_row) {
				row_y += layoutRowVertical(doc, parent, row_lines, row_y);
			}
			prev_x = line.pos.x;
			row_lines.emplace(&child, &line);
		}
	}
	// Layout last row
	row_y += layoutRowVertical(doc, parent, row_lines, row_y);
	
	// 
	for (i32 child_idx = start_span_idx; child_idx < end_span_idx; ++child_idx) {
		Element& span = doc.m_elements[parent.children[child_idx]];
		if (span.tag == Tag::IMAGE) {
			if (!span.lines.empty()) {
				span.position = span.lines[0].pos;
			}
		}
		else {
			span.size.y = row_y;
		}
	}
}

// compute wrapping on word boundaries, fill Element::lines
static void wrapText(Document& doc, Element& container) {
	container.lines.clear();
	if (!container.visible) return;

	ASSERT(!isInlineTag(container.tag));

	for (u32 i = 0, n = container.children.size(); i < n; ++i) {
		Element& child = doc.m_elements[container.children[i]];
		if (!isInlineTag(child.tag)) {
			wrapText(doc, doc.m_elements[container.children[i]]);
			continue;
		}

		i32 start_i = i; 
		i32 end_i = i + 1;
		while (end_i < container.children.size() && isInlineTag(doc.m_elements[container.children[end_i]].tag)) {
			++end_i;
		}
		i = end_i - 1;

		wrapInlineRun(doc, container, start_i, end_i);
	}
}

void Document::destroyElement(Element& el) {
	if (el.tag == Tag::INVALID) return; // already destroyed
	while (!el.children.empty()) {
		destroyElement(m_elements[el.children.last()]);
	}
	if (el.parent >= 0) {
		Element& parent = m_elements[el.parent];
		parent.children.eraseItem(el.index);
	}
	else {
		m_root.children.eraseItem(el.index);
	}
	if (m_pressed_action_element == el.index) m_pressed_action_element = Event::INVALID_ELEMENT_INDEX;
	m_id_index.erase(el.id);

	// release element's resources and turn the slot into a free list node,
	// `parent` of a free slot is the index of the next free slot
	const u32 idx = el.index;
	el.~Element();
	new (NewPlaceholder(), &el) Element(Tag::INVALID, m_allocator, *this);
	el.index = idx;
	el.parent = m_first_free_element;
	m_first_free_element = (i32)idx;
	m_layout_dirty = true;
}

Element& Document::createElement(Tag tag, i32 parent) {
	ASSERT(tag != Tag::INVALID);
	Element* el;
	if (m_first_free_element >= 0) {
		// reuse a destroyed slot, other elements don't move so pointers to them stay valid
		const u32 idx = (u32)m_first_free_element;
		el = &m_elements[idx];
		m_first_free_element = el->parent;
		el->~Element();
		new (NewPlaceholder(), el) Element(tag, m_allocator, *this);
		el->index = idx;
	}
	else {
		el = &m_elements.emplace(tag, m_allocator, *this);
		el->index = m_elements.size() - 1;
	}
	if (parent >= 0) m_elements[parent].children.push(el->index);
	else m_root.children.push(el->index);
	el->parent = parent;
	m_styles_dirty = true; // styles are applied lazily in computeLayout, so creating many elements recomputes once
	m_layout_dirty = true;
	return *el;
}

Element* Document::getElementByID(const char* id) {
	if (!id || !id[0]) return nullptr;

	StringView id_view(id);
	auto iter = m_id_index.find(id_view);
	return iter.isValid() ? &m_elements[iter.value()] : nullptr;
}

void Document::computeLayout(Vec2 canvas_size) {
	PROFILE_FUNCTION();

	// with an [doc] reference size the scale follows the canvas, which also changes every font size
	const float scale = computeScale(canvas_size);
	if (scale != m_scale) {
		m_scale = scale;
		recomputeStyles();
	}
	else if (m_styles_dirty) recomputeStyles();

	os::Timer timer;
	m_layout_duration = 0;
	m_layout_dirty = false;
	m_canvas_size = canvas_size;
	ParentContext root_inherit;
	root_inherit.size = canvas_size;
	root_inherit.content_size = canvas_size;
	m_root.size = canvas_size;
	m_root.position = {0, 0};
	m_root.width_unit.unit = Unit::PERCENT;
	m_root.width_unit.value = 100;
	m_root.height_unit.unit = Unit::PERCENT;
	m_root.height_unit.value = 100;
	computeBaseSizes(*this, m_root, root_inherit);
	computeParentRelativeWidth(*this, m_root);
	wrapText(*this, m_root);
	computeFitContentHeights(*this, m_root);		
	computeParentRelativeHeights(*this, m_root);

	// Layout root elements as if in a panel with direction=column
	float y_offset = 0;
	float prev_bottom_margin = 0;
	for (u32 idx : m_root.children) {
		Element& root = m_elements[idx];
		if (!root.visible) continue;
		if (root.height_unit.unit == Unit::PERCENT) {
			root.size.y = computeAbsoluteSize(root.height_unit, canvas_size.y, root.font_size, m_scale);
		}
		if (root.position_mode == PositionMode::ABSOLUTE) {
			const float pivot_x = computeAbsoluteSize(root.pivot_x_unit, root.size.x, root.font_size, m_scale);
			const float pivot_y = computeAbsoluteSize(root.pivot_y_unit, root.size.y, root.font_size, m_scale);
			root.position.x = root.left - pivot_x;
			root.position.y = root.top - pivot_y;
			continue;
		}
		float top_margin = root.margins.top;
		float gap = maximum(prev_bottom_margin, top_margin);
		root.position.y = y_offset + gap;
		root.position.x = root.margins.left;
		y_offset = root.position.y + root.size.y;
		prev_bottom_margin = root.margins.bottom;
	}
	
	// Layout children recursively
	for (u32 idx : m_root.children) {
		layoutChildren(*this, m_elements[idx]);
	}
	
	m_layout_duration = timer.getTimeSinceStart();
}

static u8 applyOpacityToAlpha(u8 alpha, float opacity) {
	const float a = (float)alpha * opacity;
	return (u8)minimum(255.0f, maximum(0.0f, a));
}

static StringView getAttributeValue(const Element& elem, AttributeName name);

struct InputLine {
	u32 begin; // byte range of the value
	u32 end;
};

// greedy word wrap of an [input] value; a word wider than the line is split between characters. Without wrap the value is a single line.
static void wrapInput(IFontManager& fm, IFontManager::FontHandle font, StringView text, float width, bool wrap, Array<InputLine>& lines) {
	const u32 n = (u32)text.size();
	auto fits = [&](u32 from, u32 to) { return fm.measureTextA(font, StringView(text.data + from, (u64)(to - from))).x <= width; };
	u32 begin = 0;
	while (wrap && begin < n) {
		u32 last_fit = begin; // end of the last word that fits
		u32 i = begin;
		bool full = false;
		while (i < n) {
			u32 word_end = i;
			while (word_end < n && text.data[word_end] != ' ') ++word_end;
			if (!fits(begin, word_end)) { full = true; break; }
			last_fit = word_end;
			i = word_end;
			while (i < n && text.data[i] == ' ') ++i;
		}
		if (!full) break; // the rest fits
		if (last_fit == begin) {
			// a single word is too wide: take as many characters as fit, at least one
			u32 c = utf8Next(text, begin);
			for (;;) {
				const u32 next = utf8Next(text, c);
				if (next == c || !fits(begin, next)) break;
				c = next;
			}
			last_fit = c;
		}
		lines.push({begin, last_fit});
		begin = last_fit;
		while (begin < n && text.data[begin] == ' ') ++begin;
	}
	lines.push({begin, n});
}

static void renderInput(Draw2D& draw, const Document& doc, const Element& element, Vec2 pos, Vec2 size, bool focused) {
	IFontManager::FontHandle font = element.getFontHandle();
	if (!font || !doc.m_font_manager) return;
	IFontManager& fm = *doc.m_font_manager;
	const Vec2 content_min = pos + Vec2(element.paddings.left, element.paddings.top);
	const Vec2 content_max = pos + size - Vec2(element.paddings.right, element.paddings.bottom);
	const float width = content_max.x - content_min.x;
	if (width <= 0 || content_max.y <= content_min.y) return;

	const bool placeholder = element.text.empty();
	const StringView shown = placeholder ? getAttributeValue(element, AttributeName::PLACEHOLDER) : element.text;
	Color color = element.color;
	color.a = applyOpacityToAlpha(color.a, element.opacity * (placeholder ? 0.5f : 1.f));

	StackArray<InputLine, 32> lines(doc.m_allocator);
	wrapInput(fm, font, shown, width, element.wrap, lines);
	const float line_h = fm.getHeight(font);
	const float ascender = fm.getAscender(font);

	// the caret is on the last line that starts at or before it; the text scrolls to keep it inside the box
	u32 caret_line = 0;
	float caret_x = 0;
	if (!placeholder) {
		const u32 caret = minimum(element.caret, (u32)shown.size());
		for (u32 i = 0; i < (u32)lines.size(); ++i) {
			if (lines[i].begin > caret) break;
			caret_line = i;
		}
		const InputLine& l = lines[caret_line];
		caret_x = fm.measureTextA(font, StringView(shown.data + l.begin, (u64)(minimum(caret, l.end) - l.begin))).x;
	}
	const float scroll_x = element.wrap ? 0.f : maximum(0.f, caret_x - width + 1);
	const float scroll_y = maximum(0.f, (caret_line + 1) * line_h - (content_max.y - content_min.y));

	draw.pushClipRect(content_min, content_max);
	if (color.a > 0) {
		for (u32 i = 0; i < (u32)lines.size(); ++i) {
			const InputLine& l = lines[i];
			if (l.end == l.begin) continue;
			const Vec2 baseline(floorf(content_min.x - scroll_x + 0.5f), floorf(content_min.y - scroll_y + ascender + i * line_h + 0.5f));
			draw.addText(*(const Font*)font, baseline, color, StringView(shown.data + l.begin, (u64)(l.end - l.begin)));
		}
	}
	if (focused) {
		const float x = floorf(content_min.x - scroll_x + caret_x + 0.5f);
		const float y = floorf(content_min.y - scroll_y + caret_line * line_h + 0.5f);
		Color caret_color = element.color;
		caret_color.a = applyOpacityToAlpha(caret_color.a, element.opacity);
		draw.addRectFilled(Vec2(x, y), Vec2(x + maximum(1.f, floorf(doc.m_scale + 0.5f)), y + line_h), caret_color);
	}
	draw.popClipRect();
}

static void renderBoxBackground(Draw2D& draw, const Document& doc, const Element& element, Vec2 pos, Vec2 size) {
	const auto sprite_handle = element.getSpriteHandle();
	if (doc.m_sprite_manager && sprite_handle && doc.m_sprite_manager->isReady(sprite_handle)) {
		const u8 alpha = applyOpacityToAlpha(255, element.opacity);
		if (alpha > 0) {
			static_cast<Sprite*>(sprite_handle)->render(draw, pos.x, pos.y, pos.x + size.x, pos.y + size.y, Color(255, 255, 255, alpha));
		}
	}
	else if (element.bg_color.a > 0) {
		Color bg = element.bg_color;
		bg.a = applyOpacityToAlpha(bg.a, element.opacity);
		if (bg.a > 0) {
			draw.addRectFilled(pos, pos + size, bg);
		}
	}
}

static void renderElement(Draw2D& draw, const Document& doc, u32 element_idx, const Element* parent) {
	const Element& element = *doc.getElement(element_idx);
	if (!element.visible) return;
	// snap the edges to whole pixels (layout stays exact), otherwise 1px borders land unevenly on the pixel grid and text/images blur
	const Vec2 snapped_min = Vec2(floorf(element.position.x + 0.5f), floorf(element.position.y + 0.5f));
	Vec2 snapped_max = Vec2(floorf(element.position.x + element.size.x + 0.5f), floorf(element.position.y + element.size.y + 0.5f));
	// a thin line (e.g. 0.12em at a small scale) must not round away to nothing
	if (element.size.x > 0 && snapped_max.x <= snapped_min.x) snapped_max.x = snapped_min.x + 1;
	if (element.size.y > 0 && snapped_max.y <= snapped_min.y) snapped_max.y = snapped_min.y + 1;
	Vec2 pos = snapped_min;
	Vec2 size = snapped_max - snapped_min;
	const bool use_clipping = element.clipping && size.x > 0 && size.y > 0;
	if (use_clipping) {
		draw.pushClipRect(pos, pos + size);
	}

	switch (element.tag) {
		case Tag::IMAGE: {
			const auto image_handle = element.getImageHandle();
			if (doc.m_image_manager && image_handle && doc.m_image_manager->isReady(image_handle)) {
				const u8 alpha = applyOpacityToAlpha(255, element.opacity);
				if (alpha > 0) {
					draw.addImage(static_cast<Texture*>(image_handle)->handle, pos, pos + size, Vec2(0, 0), Vec2(1, 1), Color(255, 255, 255, alpha));
				}
			}
			break;
		}
		case Tag::BOX: renderBoxBackground(draw, doc, element, pos, size); break;
		case Tag::INPUT:
			renderBoxBackground(draw, doc, element, pos, size);
			renderInput(draw, doc, element, pos, size, doc.m_focus == element_idx);
			break;
		case Tag::CANVAS: {
			const auto image_handle = element.getImageHandle();
			gpu::TextureHandle texture = gpu::INVALID_TEXTURE;
			if (image_handle) {
				if (!doc.m_image_manager || !doc.m_image_manager->isReady(image_handle)) break;
				texture = static_cast<Texture*>(image_handle)->handle;
			}
			if (element.canvas_geometry) {
				const CanvasGeometry& geometry = *element.canvas_geometry;
				draw.addMesh(texture,
					Span(geometry.vertices.begin(), geometry.vertices.size()),
					Span(geometry.indices.begin(), geometry.indices.size()),
					pos, doc.m_scale);
			}
			break;
		}
		case Tag::SPAN: {
			if (element.getFontHandle() && !element.text.empty()) {
				const Font& font = *(const Font*)element.getFontHandle();
				Color text_color = element.color;
				text_color.a = applyOpacityToAlpha(text_color.a, element.opacity);
				if (text_color.a == 0) break;
				if (!element.lines.empty()) {
					for (const SpanLine& line : element.lines) {
						draw.addText(font, line.pos, text_color, line.text);
					}
				} else {
					// fallback
					Vec2 text_pos = pos + Vec2(0, getAscender(font));
					draw.addText(font, text_pos, text_color, element.text);
				}
			}
			break;
		}
		default: break;
	}

	for (u32 child_idx : element.children) {
		renderElement(draw, doc, child_idx, &element);
	}


	if (use_clipping) {
		draw.popClipRect();
	}
}

void Document::render(Draw2D& draw) {
	PROFILE_FUNCTION();
	flushLayout();
	os::Timer timer;
	m_render_duration = 0;
	for (u32 idx : m_root.children) {
		renderElement(draw, *this, idx, nullptr);
	}
	m_render_duration = timer.getTimeSinceStart();
}

static bool contains(const Element& elem, Vec2 pos, IFontManager* font_manager) {
	Vec2 elem_pos = elem.position;
	if (elem.tag == Tag::SPAN && elem.getFontHandle() && font_manager) {
		float asc = font_manager->getAscender(elem.getFontHandle());
		elem_pos.y -= asc;
	}
	return pos.x >= elem_pos.x && pos.x <= elem_pos.x + elem.size.x &&
			pos.y >= elem_pos.y && pos.y <= elem_pos.y + elem.size.y;
}

static StringView getAttributeValue(const Element& elem, AttributeName name) {
	for (const Attribute& attr : elem.attributes) {
		if (attr.type == name) return attr.value;
	}
	return {};
}

static Element* getActionTargetAt(Document& doc, Vec2 pos) {
	for (i32 root_i = (i32)doc.m_root.children.size() - 1; root_i >= 0; --root_i) {
		const u32 idx = doc.m_root.children[root_i];
		Element* root = &doc.m_elements[idx];
		if (!root->visible) continue;
		if (!contains(*root, pos, doc.m_font_manager)) continue;

		StackArray<u32, 16> path(doc.m_allocator);
		path.push(idx);

		Element* elem = root;
		for (;;) {
			bool found_child = false;
			for (i32 child_i = (i32)elem->children.size() - 1; child_i >= 0; --child_i) {
				const u32 child_id = elem->children[child_i];
				Element* child = &doc.m_elements[child_id];
				if (!child->visible) continue;
				if (contains(*child, pos, doc.m_font_manager)) {
					path.push(child_id);
					elem = child;
					found_child = true;
					break;
				}
			}
			if (!found_child) break;
		}

		for (i32 i = (i32)path.size() - 1; i >= 0; --i) {
			Element& candidate = doc.m_elements[path[i]];
			if (candidate.tag != Tag::BOX) continue;
			if (!getAttributeValue(candidate, AttributeName::ON_CLICK).empty()) {
				return &candidate;
			}
		}

		return nullptr;
	}

	return nullptr;
}

void Document::addClass(u32 element_index, StringView classname) {
	StaticString<256> tmp(".", classname);
	addClassRaw(element_index, tmp);
}

void Document::addClassRaw(u32 element_index, StringView classname) {
	if (element_index >= (u32)m_elements.size()) return;
	if (classname.empty()) return;
	
	Element& elem = m_elements[element_index];
	
	InternString class_id = m_intern_table.intern(classname);
	if (hasClassId(elem.classes, class_id)) return;
	
	elem.classes.push(class_id);

	recomputeStyles();
	invalidateLayout();
}

void Document::removeClass(u32 element_index, StringView classname) {
	StaticString<256> tmp(".", classname);
	removeClassRaw(element_index, tmp);
}

void Document::removeClassRaw(u32 element_index, StringView classname) {
	if (element_index >= (u32)m_elements.size()) return;
	if (classname.empty()) return;
	
	Element& elem = m_elements[element_index];
	InternString class_id = m_intern_table.intern(classname);
	
	for (i32 i = 0; i < (i32)elem.classes.size(); ++i) {
		if (elem.classes[i] == class_id) {
			elem.classes.erase(i);
			break;
		}
	}
	
	recomputeStyles();
	invalidateLayout();
}

Element* Document::getElementAt(Vec2 pos) {
	flushLayout();
	for (i32 i = (i32)m_root.children.size() - 1; i >= 0; --i) {
		const u32 idx = m_root.children[i];
		Element* root = &m_elements[idx]; 
		if (!root->visible) continue;
		if (!contains(*root, pos, m_font_manager)) continue;

		Element* elem = root;
		for (;;) {
			bool found_child = false;
			for (i32 j = (i32)elem->children.size() - 1; j >= 0; --j) {
				const u32 child_id = elem->children[j];
				Element* child = &m_elements[child_id];
				if (!child->visible) continue;
				if (contains(*child, pos, m_font_manager)) {
					elem = child;
					found_child = true;
					break;
				}
			}
			if (!found_child) return elem;
		}
	}
	return nullptr;
}

static void loadResources(Document& doc, u32 element_index, const ParentContext& parent) {
	Element& elem = doc.m_elements[element_index];
	ParentContext ctx = parent;

	elem.font_size = ctx.font_size;
	bool has_bg_image = false;

	for (const Attribute& attr : elem.attributes) {
		switch (attr.type) {
			case AttributeName::FONT: ctx.font = attr.value; break;
			case AttributeName::FONT_SCALE: ctx.font_scale = attr.font_size; break;
			case AttributeName::FONT_SIZE:
				elem.font_size = attr.font_size * doc.m_scale;
				ctx.font_size = elem.font_size;
				break;
			case AttributeName::SRC: {
				if ((elem.tag == Tag::IMAGE || elem.tag == Tag::CANVAS) && doc.m_image_manager && !attr.value.empty()) {
					elem.setImageHandle(doc.m_image_manager->loadImage(attr.value));
				}
				break;
			}
			case AttributeName::BG_IMAGE: {
				has_bg_image = true;
				elem.setSpriteHandle(doc.acquireSprite(attr.value));
				break;
			}
			default: break;
		}
	}

	// TODO what about other properties?
	// a state rule (:hover) that no longer applies must not leave its image behind
	if (!has_bg_image) elem.setSpriteHandle(nullptr);

	if (!ctx.font.empty() && doc.m_font_manager) {
		elem.setFontHandle(doc.m_font_manager->loadFont(ctx.font, (i32)(ctx.font_size * ctx.font_scale)));
	}

	for (u32 child_idx : elem.children) {
		loadResources(doc, child_idx, ctx);
	}
}

bool Document::parse(StringView content, const char* filename, SourceMap* source_map) {
	PROFILE_FUNCTION();
	os::Timer timer;
	m_parse_duration = 0;
	m_elements.clear();
	m_first_free_element = -1;
	m_id_index.clear();
	unloadSprites();
	m_root.children.clear();
	m_stylesheet.m_rules.clear();
	m_reference_width = 0;
	m_reference_height = 0;
	m_min_scale = 0;
	m_max_scale = 0;
	m_scale_match = ScaleMatch::HEIGHT;
	m_has_doc_tag = false;
	m_content = content;
	m_tokenizer.m_filename = filename;
	m_tokenizer.m_document = m_content;
	m_tokenizer.m_current = m_content.c_str();
	m_tokenizer.m_current_token = m_tokenizer.nextToken();
	m_source_map = source_map;
	if (m_source_map) m_source_map->clear();
	const bool parsed = parseElements(0xFFFF'FFFF);
	m_source_map = nullptr;
	if (!parsed) return false;
	for (u32 i = 0, c = (u32)m_elements.size(); i < c; ++i) {
		const StringView id = m_elements[i].id;
		if (id.empty()) continue;
		if (m_id_index.find(id).isValid()) {
			error(id, m_tokenizer, "duplicate id '", id, "'");
			m_id_index.clear();
			return false;
		}
		m_id_index.insert(id, i);
	}
	m_stylesheet.buildIndex();
	m_scale = computeScale(m_canvas_size);
	recomputeStyles();

	// the stylesheet is only applied to an element while its rule matches (:hover, ...), so its sprites would load on first use: load them now
	for (const StyleRule& rule : m_stylesheet.m_rules) {
		for (const Attribute& attr : rule.attributes) {
			if (attr.type != AttributeName::BG_IMAGE || attr.value.empty()) continue;
			acquireSprite(attr.value);
		}
	}

	m_parse_duration = timer.getTimeSinceStart();
	return true;
}

Span<const Event> Document::getEvents() {
	return Span(m_events.begin(), m_events.size());
}

void Document::clearEvents() {
	m_events.clear();
}

void Document::injectEvent(const InputSystem::Event& event) {
	switch (event.type) {
		case InputEventType::MOUSE_BUTTON: {
			const auto& btn = event.data.mouse_button;
			Event ui_event;
			ui_event.type = btn.down ? EventType::MOUSE_DOWN : EventType::MOUSE_UP;
			ui_event.position = Vec2(btn.x, btn.y);
			ui_event.key_code = (i32)btn.button;
			Element* elem = getElementAt(ui_event.position);
			ui_event.element_index = elem ? u32(elem - m_elements.begin()) : Event::INVALID_ELEMENT_INDEX;
			m_events.push(ui_event);
			if (btn.down) {
				if (btn.button == os::MouseButton::LEFT) {
					Element* action_elem = getActionTargetAt(*this, ui_event.position);
					m_pressed_action_element = action_elem ? u32(action_elem - m_elements.begin()) : Event::INVALID_ELEMENT_INDEX;
				}
				// a press on an [input] (or inside one) focuses it, a press anywhere else drops the focus
				u32 input_index = Event::INVALID_ELEMENT_INDEX;
				for (const Element* e = elem; e; e = e->parent >= 0 ? &m_elements[e->parent] : nullptr) {
					if (e->tag == Tag::INPUT) {
						input_index = e->index;
						break;
					}
				}
				if (input_index != m_focus) {
					setFocus(input_index);
					if (input_index != Event::INVALID_ELEMENT_INDEX) {
						m_elements[input_index].caret = (u32)m_elements[input_index].getText().size();
					}
				}
			}
			if (!btn.down && btn.button == os::MouseButton::LEFT) {
				const u32 pressed = m_pressed_action_element;
				m_pressed_action_element = Event::INVALID_ELEMENT_INDEX;
				Element* action_elem = getActionTargetAt(*this, ui_event.position);
				const u32 released = action_elem ? u32(action_elem - m_elements.begin()) : Event::INVALID_ELEMENT_INDEX;
				const StringView action = (action_elem && released == pressed) ? getAttributeValue(*action_elem, AttributeName::ON_CLICK) : StringView();
				if (!action.empty()) {
					Event action_event;
					action_event.type = EventType::ACTION;
					action_event.position = ui_event.position;
					action_event.element_index = released;
					action_event.key_code = ui_event.key_code;
					action_event.action = action;
					m_events.push(action_event);
				}
			}
			break;
		}
		case InputEventType::KEYBOARD: {
			const auto& key = event.data.keyboard;
			Event ui_event;
			ui_event.type = key.down ? EventType::KEY_DOWN : EventType::KEY_UP;
			ui_event.key_code = (i32)key.keycode;
			ui_event.position = Vec2(0, 0);
			dropHiddenFocus();
			ui_event.element_index = m_focus;
			if (m_focus != Event::INVALID_ELEMENT_INDEX && key.down) inputKey(m_focus, key.keycode);
			m_events.push(ui_event);
			break;
		}
		case InputEventType::AXIS: {
			if (event.device->type == InputDeviceType::MOUSE) {
				flushLayout(); // an earlier event (:hover) or a script may have changed the layout, don't hit test the old bounds
				Vec2 pos(event.data.axis.x_abs, event.data.axis.y_abs);
				StackArray<u32, 16> new_hovered_path(m_allocator);
				// topmost first (the last in document order is drawn last), like getActionTargetAt: an overlay must hide what is under it
				for (i32 root_i = (i32)m_root.children.size() - 1; root_i >= 0; --root_i) {
					const u32 idx = m_root.children[root_i];
					Element* root = &m_elements[idx];
					if (!root->visible) continue;
					if (!contains(*root, pos, m_font_manager)) continue;

					new_hovered_path.push(idx);
					Element* elem = root;
					for (;;) {
						bool found_child = false;
						for (i32 child_i = (i32)elem->children.size() - 1; child_i >= 0; --child_i) {
							const u32 child_id = elem->children[child_i];
							Element* child = &m_elements[child_id];
							if (!child->visible) continue;
							if (contains(*child, pos, m_font_manager)) {
								new_hovered_path.push(child_id);
								elem = child;
								found_child = true;
								break;
							}
						}
						if (!found_child) break;
					}
					break;
				}

				u32 common_prefix = 0;
				const u32 old_size = (u32)m_hovered_elements.size();
				const u32 new_size = (u32)new_hovered_path.size();
				const u32 min_size = minimum(old_size, new_size);
				while (common_prefix < min_size && m_hovered_elements[common_prefix] == new_hovered_path[common_prefix]) {
					++common_prefix;
				}

				for (i32 i = (i32)old_size - 1; i >= (i32)common_prefix; --i) {
					Event leave_event;
					leave_event.type = EventType::MOUSE_LEAVE;
					leave_event.position = pos;
					leave_event.element_index = m_hovered_elements[i];
					m_events.push(leave_event);
					removeClassRaw(leave_event.element_index, ":hover");
				}

				for (u32 i = common_prefix; i < new_size; ++i) {
					Event enter_event;
					enter_event.type = EventType::MOUSE_ENTER;
					enter_event.position = pos;
					enter_event.element_index = new_hovered_path[i];
					m_events.push(enter_event);
					addClassRaw(enter_event.element_index, ":hover");
				}

				m_hovered_elements.clear();
				for (u32 hovered_idx : new_hovered_path) {
					m_hovered_elements.push(hovered_idx);
				}

				u32 new_hovered_index = new_hovered_path.empty() ? Event::INVALID_ELEMENT_INDEX : new_hovered_path.back();

				Event ui_event;
				ui_event.type = EventType::MOUSE_MOVE;
				ui_event.position = pos;
				ui_event.element_index = new_hovered_index;
				m_events.push(ui_event);
			}
			break;
		}
		case InputEventType::MOUSE_WHEEL: {
			Event ui_event;
			ui_event.type = EventType::MOUSE_WHEEL;
			ui_event.position = Vec2(event.data.mouse_wheel.x, event.data.mouse_wheel.y);
			ui_event.wheel_y = event.data.mouse_wheel.y;
			Element* elem = getElementAt(ui_event.position);
			ui_event.element_index = elem ? u32(elem - m_elements.begin()) : Event::INVALID_ELEMENT_INDEX;
			m_events.push(ui_event);
			break;
		}
		case InputEventType::TEXT_INPUT: {
			Event ui_event;
			ui_event.type = EventType::TEXT_INPUT;
			ui_event.text_utf8 = event.data.text.utf8;
			dropHiddenFocus();
			ui_event.element_index = m_focus;
			if (m_focus != Event::INVALID_ELEMENT_INDEX) {
				char bytes[5] = {};
				memcpy(bytes, &event.data.text.utf8, 4);
				// control characters (enter, tab, escape) are keys, not text
				if ((u8)bytes[0] >= 32 && bytes[0] != 127) inputText(m_focus, StringView(bytes));
			}
			m_events.push(ui_event);
			break;
		}
		default:
			break;
	}
}

bool Document::areDependenciesReady() const {
	if (m_sprite_manager) {
		for (ISpriteManager::SpriteHandle handle : m_sprites) if (handle && !m_sprite_manager->isReady(handle)) return false;
	}
	for (const Element& elem : m_elements) {
		const auto image_handle = elem.getImageHandle();
		if (m_image_manager && image_handle && !m_image_manager->isReady(image_handle)) return false;
		if (elem.getFontHandle() && !m_font_manager->isReady(elem.getFontHandle())) return false;
	}
	return true;
}

float Document::computeScale(Vec2 canvas_size) const {
	if ((m_reference_width <= 0 && m_reference_height <= 0) || canvas_size.x <= 0 || canvas_size.y <= 0) return m_dpi_scale;

	const float sx = m_reference_width > 0 ? canvas_size.x / m_reference_width : 0.f;
	const float sy = m_reference_height > 0 ? canvas_size.y / m_reference_height : 0.f;
	float scale = sx > 0 ? sx : sy; // a single reference dimension is all there is to match
	if (sx > 0 && sy > 0) {
		switch (m_scale_match) {
			case ScaleMatch::HEIGHT: scale = sy; break;
			case ScaleMatch::WIDTH: scale = sx; break;
			case ScaleMatch::MIN: scale = minimum(sx, sy); break;
			case ScaleMatch::MAX: scale = maximum(sx, sy); break;
		}
	}
	if (m_min_scale > 0) scale = maximum(scale, m_min_scale);
	if (m_max_scale > 0) scale = minimum(scale, m_max_scale);
	return scale;
}

void Document::setDPIScale(float scale) {
	if (scale <= 0) scale = 1.0f;
	m_dpi_scale = scale;
	const float effective = computeScale(m_canvas_size);
	if (m_scale == effective) return;
	m_scale = effective;
	recomputeStyles();
	invalidateLayout();
}

void Document::recomputeStyles() {
	PROFILE_FUNCTION();
	m_styles_dirty = false;

	for (Element& elem : m_elements) {
		for (i32 i = elem.attributes.size() - 1; i >= 0; --i) {
			if (elem.attributes[i].source == AttributeSource::STYLESHEET) {
				elem.attributes.erase(i);
			}
		}
	}

	ParentContext ctx;
	ctx.font_size = 12.0f * m_scale;
	ctx.font = "/engine/editor/fonts/JetBrainsMono-Regular.ttf";
	{
		PROFILE_BLOCK("apply stylesheet");
		for (u32 idx : m_root.children) {
			applyStylesheet(*this, idx, ctx);
		}
	}
	
	{
		PROFILE_BLOCK("load resources");
		for (u32 idx : m_root.children) {
			loadResources(*this, idx, ctx);
		}
	}
}

InternTable::~InternTable() {
	map.clear();
	strings.clear();
	arena.reset();
}

InternString InternTable::intern(StringView s) {
	auto iter = map.find(s);
	if (iter.isValid()) return (InternString)iter.value();
	
	InternString id = (InternString)(strings.size() + 1); // 0 is reserved for invalid
	char* data = (char*)arena.allocate(s.length + 1, alignof(char));
	memcpy(data, s.data, s.length);
	data[s.length] = '\0';
	StringView stable(data, s.length);
	strings.push(stable);
	map.insert(stable, (u32)id);
	return id;
}

StringView InternTable::resolve(InternString id) const {
	if (id == InternString::INVALID || (size_t)id > strings.size()) return StringView();
	return strings[(size_t)id - 1];
}

} // namespace Lumix::ui
