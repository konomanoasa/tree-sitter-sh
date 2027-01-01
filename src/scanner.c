#include "arithmetic.h"
#include "input.h"
#include "tokens.h"
#include "tree_sitter/alloc.h"
#include "tree_sitter/parser.h"

#include <limits.h>
#include <stdbool.h>
#include <stdint.h>
#include <string.h>

#ifndef TREE_SITTER_SERIALIZATION_BUFFER_SIZE
#define TREE_SITTER_SERIALIZATION_BUFFER_SIZE 1024
#endif

#define SCANNER_SERIALIZATION_VERSION 36
#define SCANNER_STATE_CAPACITY (TREE_SITTER_SERIALIZATION_BUFFER_SIZE - 1)

enum LexicalSourceKind {
  LEXICAL_SOURCE_NONE,
  LEXICAL_SOURCE_TEXT,
  LEXICAL_SOURCE_PHYSICAL,
  LEXICAL_SOURCE_WHOLE,
};

struct LexicalSource {
  enum LexicalSourceKind kind;
  enum Token piece;
  enum Token prefix;
};

static const struct LexicalSource LEXICAL_SOURCES[TOKEN_COUNT] = {
#define LEXICAL_SOURCE_ENTRY(begin, piece) \
  [begin] = {LEXICAL_SOURCE_TEXT, piece, TOKEN_COUNT},
  SH_LEXICAL_SOURCE_TOKENS(LEXICAL_SOURCE_ENTRY)
#undef LEXICAL_SOURCE_ENTRY
#define PHYSICAL_SOURCE_ENTRY(begin, prefix, character) \
  [begin] = {LEXICAL_SOURCE_PHYSICAL, character, prefix},
    SH_PHYSICAL_SOURCE_TOKENS(PHYSICAL_SOURCE_ENTRY)
#undef PHYSICAL_SOURCE_ENTRY
#define WHOLE_SOURCE_ENTRY(begin, whole) \
  [whole] = {LEXICAL_SOURCE_WHOLE, whole, TOKEN_COUNT},
      SH_WHOLE_SOURCE_TOKENS(WHOLE_SOURCE_ENTRY)
#undef WHOLE_SOURCE_ENTRY
};

static const enum Token WHOLE_SOURCES[TOKEN_COUNT] = {
#define WHOLE_SOURCE_SYMBOL(begin, whole) [begin] = whole,
  SH_WHOLE_SOURCE_TOKENS(WHOLE_SOURCE_SYMBOL)
#undef WHOLE_SOURCE_SYMBOL
};

static const enum Token WORD_INITIAL_SYMBOLS[] = {
  LITERAL_BEGIN,
  WORD_FALLBACK_LITERAL_BEGIN,
  WORD_PATTERN_BRACKET_OPEN,
  PATTERN_STAR_BEGIN,
  PATTERN_QUESTION_BEGIN,
  ESCAPED_CHARACTER_BEGIN,
  SQ_OPEN,
  DQ_OPEN,
  DOLLAR_SQ_DOLLAR,
  DOLLAR_EXPANSION_START,
  BACKQUOTE_START,
};

static enum Token word_initial_source_symbol(enum Token symbol) {
  switch (symbol) {
#define WHOLE_SOURCE_BEGIN(begin, whole) \
  case whole: \
    symbol = begin; \
    break;
    SH_WHOLE_SOURCE_TOKENS(WHOLE_SOURCE_BEGIN)
#undef WHOLE_SOURCE_BEGIN
    default:
      break;
  }
  return symbol >= WORD_INITIAL_LITERAL_BEGIN &&
      symbol <= WORD_INITIAL_BACKQUOTE_START
    ? WORD_INITIAL_SYMBOLS[symbol - WORD_INITIAL_LITERAL_BEGIN]
    : symbol;
}

enum ArithmeticOperatorCategory {
  ARITHMETIC_OPERATOR_CATEGORY_ASSIGNMENT,
  ARITHMETIC_OPERATOR_CATEGORY_QUESTION,
  ARITHMETIC_OPERATOR_CATEGORY_COLON,
  ARITHMETIC_OPERATOR_CATEGORY_LOGICAL_OR,
  ARITHMETIC_OPERATOR_CATEGORY_LOGICAL_AND,
  ARITHMETIC_OPERATOR_CATEGORY_BITWISE_OR,
  ARITHMETIC_OPERATOR_CATEGORY_BITWISE_XOR,
  ARITHMETIC_OPERATOR_CATEGORY_BITWISE_AND,
  ARITHMETIC_OPERATOR_CATEGORY_EQUALITY,
  ARITHMETIC_OPERATOR_CATEGORY_RELATIONAL,
  ARITHMETIC_OPERATOR_CATEGORY_SHIFT,
  ARITHMETIC_OPERATOR_CATEGORY_ADDITIVE,
  ARITHMETIC_OPERATOR_CATEGORY_MULTIPLICATIVE,
  ARITHMETIC_OPERATOR_CATEGORY_COUNT,
};

static const enum Token
  ARITHMETIC_OPERATOR_BOUNDARIES[ARITHMETIC_OPERATOR_CATEGORY_COUNT] = {
    [ARITHMETIC_OPERATOR_CATEGORY_ASSIGNMENT] =
      ARITHMETIC_ASSIGNMENT_OPERATOR_BOUNDARY,
    [ARITHMETIC_OPERATOR_CATEGORY_QUESTION] =
      ARITHMETIC_QUESTION_OPERATOR_BOUNDARY,
    [ARITHMETIC_OPERATOR_CATEGORY_COLON] = ARITHMETIC_COLON_OPERATOR_BOUNDARY,
    [ARITHMETIC_OPERATOR_CATEGORY_LOGICAL_OR] =
      ARITHMETIC_LOGICAL_OR_OPERATOR_BOUNDARY,
    [ARITHMETIC_OPERATOR_CATEGORY_LOGICAL_AND] =
      ARITHMETIC_LOGICAL_AND_OPERATOR_BOUNDARY,
    [ARITHMETIC_OPERATOR_CATEGORY_BITWISE_OR] =
      ARITHMETIC_BITWISE_OR_OPERATOR_BOUNDARY,
    [ARITHMETIC_OPERATOR_CATEGORY_BITWISE_XOR] =
      ARITHMETIC_BITWISE_XOR_OPERATOR_BOUNDARY,
    [ARITHMETIC_OPERATOR_CATEGORY_BITWISE_AND] =
      ARITHMETIC_BITWISE_AND_OPERATOR_BOUNDARY,
    [ARITHMETIC_OPERATOR_CATEGORY_EQUALITY] =
      ARITHMETIC_EQUALITY_OPERATOR_BOUNDARY,
    [ARITHMETIC_OPERATOR_CATEGORY_RELATIONAL] =
      ARITHMETIC_RELATIONAL_OPERATOR_BOUNDARY,
    [ARITHMETIC_OPERATOR_CATEGORY_SHIFT] = ARITHMETIC_SHIFT_OPERATOR_BOUNDARY,
    [ARITHMETIC_OPERATOR_CATEGORY_ADDITIVE] =
      ARITHMETIC_ADDITIVE_OPERATOR_BOUNDARY,
    [ARITHMETIC_OPERATOR_CATEGORY_MULTIPLICATIVE] =
      ARITHMETIC_MULTIPLICATIVE_OPERATOR_BOUNDARY,
};

struct HereDocument {
  uint8_t *delimiter;
  size_t delimiter_length;
  size_t declaration_depth;
  bool quoted;
  bool strip_tabs;
  bool ending;
};

struct HereDocumentFrame {
  struct HereDocument *documents;
  size_t count;
  size_t body_backquote_depth;
  bool at_line_start;
};

struct SourceContext {
  enum Token opener;
  size_t stage_count;
  size_t count;
  size_t substitution_depth;
  uint32_t bracket_chains;
  bool local_disabled;
};

struct ContinuationChange {
  size_t remaining;
  bool disabled;
};

struct LexicalEmission {
  size_t prefix_remaining;
  struct ContinuationChange *changes;
  size_t change_count;
  enum Token symbol;
  size_t remaining;
  uint32_t bracket_chains;
  bool active;
  bool removed_newline;
  bool ends_assignment_colon;
  bool tracks_brackets;
};

struct Scanner {
  struct HereDocument *pending_documents;
  size_t pending_count;
  struct HereDocumentFrame active_frame;
  struct HereDocumentFrame *suspended_frames;
  size_t suspended_frame_count;
  bool sequence_end_pending;
  size_t backquote_depth;
  size_t substitution_depth;
  struct SourceSnapshot source;
  struct SourceContext *contexts;
  size_t context_count;
  struct LexicalEmission emission;
  bool assignment_tilde_allowed;
  bool here_document_end_line_consumed;
};

struct ByteBuffer {
  char *data;
  size_t length;
  size_t capacity;
  size_t limit;
  bool failed;
};

static bool scanner_state_fits(const struct Scanner *scanner);

static bool is_here_document_context(enum Token opener) {
  return opener == HERE_DOCUMENT_BODY_START ||
    opener == QUOTED_HERE_DOCUMENT_BODY_START;
}

static bool is_arithmetic_context(enum Token opener) {
  return opener == ARITHMETIC_LEFT_PARENTHESIS ||
    opener == ARITHMETIC_DYNAMIC_LEFT_PARENTHESIS ||
    opener == ARITHMETIC_SOURCE_LEFT_PARENTHESIS;
}

static bool is_backquote_context(enum Token opener) {
  return opener == BACKQUOTE_START || opener == DOUBLE_QUOTED_BACKQUOTE_START;
}

static bool is_enclosing_context(enum Token opener) {
  return is_here_document_context(opener) || is_backquote_context(opener);
}

struct ReservedWord {
  const char *text;
  enum Token symbol;
};

static const struct ReservedWord RESERVED_WORDS[] = {
  {"if", IF_KEYWORD},
  {"then", THEN_KEYWORD},
  {"elif", ELIF_KEYWORD},
  {"else", ELSE_KEYWORD},
  {"fi", FI_KEYWORD},
  {"for", FOR_KEYWORD},
  {"in", IN_KEYWORD},
  {"do", DO_KEYWORD},
  {"done", DONE_KEYWORD},
  {"case", CASE_KEYWORD},
  {"esac", ESAC_KEYWORD},
  {"while", WHILE_KEYWORD},
  {"until", UNTIL_KEYWORD},
};

static const struct ReservedWord *find_reserved_word(const char *word) {
  size_t word_count = sizeof(RESERVED_WORDS) / sizeof(RESERVED_WORDS[0]);
  for (size_t index = 0; index < word_count; index += 1) {
    if (strcmp(word, RESERVED_WORDS[index].text) == 0) {
      return &RESERVED_WORDS[index];
    }
  }
  return NULL;
}

static bool is_special_builtin_name(const char *word) {
  static const char *const names[] = {
    "break",
    "continue",
    "eval",
    "exec",
    "exit",
    "export",
    "readonly",
    "return",
    "set",
    "shift",
    "times",
    "trap",
    "unset",
  };
  for (size_t index = 0; index < sizeof(names) / sizeof(names[0]); index += 1) {
    if (strcmp(word, names[index]) == 0) {
      return true;
    }
  }
  return false;
}

static void backquote_stages(bool quoted, struct SourceStage *stages) {
  stages[0] = source_stage(SOURCE_REMOVE_CONTINUATIONS);
  stages[1] = source_stage(SOURCE_BACKQUOTE_DECODE);
  stages[1].quoted = quoted;
  stages[2] = source_stage(SOURCE_REMOVE_CONTINUATIONS);
}

static void here_document_body_stages(
  const struct HereDocument *document,
  struct SourceStage *stages
) {
  stages[0] = source_stage(SOURCE_REMOVE_CONTINUATIONS);
  stages[0].disabled = true;
  stages[1] = source_stage(SOURCE_REMOVE_CONTINUATIONS);
  stages[1].disabled = document->quoted;
  stages[2] = source_stage(SOURCE_STRIP_LEADING_TABS);
  stages[2].disabled = !document->strip_tabs;
  stages[3] = source_stage(SOURCE_REMOVE_CONTINUATIONS);
  stages[3].disabled = true;
}

static void clear_document(struct HereDocument *document) {
  ts_free(document->delimiter);
  *document = (struct HereDocument){0};
}

static bool
copy_document(const struct HereDocument *document, struct HereDocument *copy) {
  *copy = *document;
  copy->delimiter = NULL;
  if (document->delimiter_length == 0) {
    return true;
  }
  copy->delimiter = ts_malloc(document->delimiter_length);
  if (copy->delimiter == NULL) {
    return false;
  }
  memcpy(copy->delimiter, document->delimiter, document->delimiter_length);
  return true;
}

static void
clear_document_array(struct HereDocument **documents, size_t *count) {
  for (size_t index = 0; index < *count; index += 1) {
    clear_document(&(*documents)[index]);
  }

  ts_free(*documents);
  *documents = NULL;
  *count = 0;
}

static void discard_documents_above(
  struct HereDocument **documents,
  size_t *count,
  size_t depth
) {
  size_t retained = 0;
  for (size_t index = 0; index < *count; index += 1) {
    struct HereDocument *document = &(*documents)[index];
    if (document->declaration_depth > depth) {
      clear_document(document);
    } else {
      (*documents)[retained] = *document;
      retained += 1;
    }
  }
  if (retained == 0) {
    ts_free(*documents);
    *documents = NULL;
  }
  *count = retained;
}

static void clear_scanner(struct Scanner *scanner) {
  ts_free(scanner->emission.changes);
  source_snapshot_clear(&scanner->source);
  ts_free(scanner->contexts);
  clear_document_array(&scanner->pending_documents, &scanner->pending_count);
  clear_document_array(
    &scanner->active_frame.documents,
    &scanner->active_frame.count
  );
  for (size_t index = 0; index < scanner->suspended_frame_count; index += 1) {
    clear_document_array(
      &scanner->suspended_frames[index].documents,
      &scanner->suspended_frames[index].count
    );
  }
  ts_free(scanner->suspended_frames);
  *scanner = (struct Scanner){0};
}

static size_t enclosing_substitution_depth(const struct Scanner *scanner) {
  return scanner->substitution_depth + scanner->backquote_depth;
}

static bool here_document_is_startable(
  const struct Scanner *scanner,
  const struct HereDocument *document
) {
  return document->declaration_depth >= enclosing_substitution_depth(scanner);
}

static bool has_startable_pending_document(const struct Scanner *scanner) {
  for (size_t index = 0; index < scanner->pending_count; index += 1) {
    if (
      here_document_is_startable(scanner, &scanner->pending_documents[index])
    ) {
      return true;
    }
  }
  return false;
}

static void discard_enclosed_pending_documents(struct Scanner *scanner) {
  discard_documents_above(
    &scanner->pending_documents,
    &scanner->pending_count,
    enclosing_substitution_depth(scanner)
  );
}

static bool append_document(
  struct HereDocument **documents,
  size_t *count,
  struct HereDocument document
) {
  if (*count >= SIZE_MAX / sizeof(struct HereDocument)) {
    return false;
  }

  size_t next_count = *count + 1;
  struct HereDocument *resized =
    ts_realloc(*documents, next_count * sizeof(struct HereDocument));
  if (resized == NULL) {
    return false;
  }

  resized[*count] = document;
  *documents = resized;
  *count = next_count;
  return true;
}

static bool
append_pending_document(struct Scanner *scanner, struct HereDocument document) {
  document.declaration_depth = enclosing_substitution_depth(scanner);

  if (!append_document(
        &scanner->pending_documents,
        &scanner->pending_count,
        document
      )) {
    return false;
  }

  if (!scanner_state_fits(scanner)) {
    scanner->pending_count -= 1;
    scanner->pending_documents[scanner->pending_count] =
      (struct HereDocument){0};
    return false;
  }
  return true;
}

static bool partition_pending_documents(
  const struct Scanner *scanner,
  struct HereDocument **startable,
  size_t *startable_count,
  struct HereDocument **retained,
  size_t *retained_count
) {
  *startable_count = 0;
  for (size_t index = 0; index < scanner->pending_count; index += 1) {
    if (
      here_document_is_startable(scanner, &scanner->pending_documents[index])
    ) {
      *startable_count += 1;
    }
  }
  *retained_count = scanner->pending_count - *startable_count;
  *startable = NULL;
  *retained = NULL;
  if (*startable_count == 0) {
    return false;
  }
  if (*retained_count == 0) {
    *startable = scanner->pending_documents;
    return true;
  }
  *startable = ts_calloc(*startable_count, sizeof(struct HereDocument));
  *retained = ts_calloc(*retained_count, sizeof(struct HereDocument));
  if (*startable == NULL || *retained == NULL) {
    ts_free(*startable);
    ts_free(*retained);
    return false;
  }
  size_t startable_index = 0;
  size_t retained_index = 0;
  for (size_t index = 0; index < scanner->pending_count; index += 1) {
    struct HereDocument *document = &scanner->pending_documents[index];
    if (here_document_is_startable(scanner, document)) {
      (*startable)[startable_index++] = *document;
    } else {
      (*retained)[retained_index++] = *document;
    }
  }
  return true;
}

/* Rollback must retain reallocated frames. */
static bool
suspend_active_documents(struct Scanner *scanner, struct Scanner *next) {
  if (
    scanner->suspended_frame_count >=
    SIZE_MAX / sizeof(struct HereDocumentFrame)
  ) {
    return false;
  }
  struct HereDocumentFrame *frames = ts_realloc(
    scanner->suspended_frames,
    (scanner->suspended_frame_count + 1) * sizeof(struct HereDocumentFrame)
  );
  if (frames == NULL) {
    return false;
  }
  scanner->suspended_frames = frames;
  frames[scanner->suspended_frame_count] = scanner->active_frame;
  next->suspended_frames = frames;
  next->suspended_frame_count = scanner->suspended_frame_count + 1;
  next->active_frame.at_line_start = false;
  return true;
}

static bool activate_startable_pending_documents(struct Scanner *scanner) {
  struct HereDocument *startable;
  struct HereDocument *retained;
  size_t startable_count;
  size_t retained_count;
  if (!partition_pending_documents(
        scanner,
        &startable,
        &startable_count,
        &retained,
        &retained_count
      )) {
    return false;
  }

  struct Scanner next = *scanner;
  next.pending_documents = retained;
  next.pending_count = retained_count;
  next.active_frame.documents = startable;
  next.active_frame.count = startable_count;
  next.active_frame.body_backquote_depth = scanner->backquote_depth;
  bool fits = (scanner->active_frame.count == 0 ||
                suspend_active_documents(scanner, &next)) &&
    scanner_state_fits(&next);
  if (!fits) {
    if (next.suspended_frame_count > scanner->suspended_frame_count) {
      scanner->suspended_frames[scanner->suspended_frame_count] =
        (struct HereDocumentFrame){0};
    }
    if (retained_count > 0) {
      ts_free(startable);
      ts_free(retained);
    }
    return false;
  }

  if (retained_count > 0) {
    ts_free(scanner->pending_documents);
  }
  *scanner = next;
  return true;
}

static void restore_suspended_documents(struct Scanner *scanner) {
  if (scanner->suspended_frame_count == 0) {
    return;
  }

  clear_document_array(
    &scanner->active_frame.documents,
    &scanner->active_frame.count
  );
  scanner->suspended_frame_count -= 1;
  scanner->active_frame =
    scanner->suspended_frames[scanner->suspended_frame_count];

  if (scanner->suspended_frame_count == 0) {
    ts_free(scanner->suspended_frames);
    scanner->suspended_frames = NULL;
  }
}

static void finish_active_document(struct Scanner *scanner) {
  struct HereDocumentFrame *frame = &scanner->active_frame;
  scanner->backquote_depth = frame->body_backquote_depth;
  clear_document(&frame->documents[0]);
  frame->count -= 1;

  if (frame->count > 0) {
    memmove(
      frame->documents,
      frame->documents + 1,
      frame->count * sizeof(struct HereDocument)
    );
    return;
  }

  ts_free(frame->documents);
  frame->documents = NULL;
  scanner->sequence_end_pending = true;
}

static bool grow_byte_buffer(struct ByteBuffer *buffer, size_t minimum) {
  if (buffer->limit != 0 && minimum > buffer->limit) {
    buffer->failed = true;
    return false;
  }

  size_t capacity = buffer->capacity == 0 ? 32 : buffer->capacity;
  while (capacity < minimum) {
    if (capacity > SIZE_MAX / 2) {
      capacity = SIZE_MAX;
      break;
    }
    capacity *= 2;
  }

  if (buffer->limit != 0 && capacity > buffer->limit) {
    capacity = buffer->limit;
  }

  if (capacity < minimum) {
    buffer->failed = true;
    return false;
  }

  char *resized = ts_realloc(buffer->data, capacity);
  if (resized == NULL) {
    buffer->failed = true;
    return false;
  }

  buffer->data = resized;
  buffer->capacity = capacity;
  return true;
}

static bool
append_bytes(struct ByteBuffer *buffer, const uint8_t *bytes, size_t length) {
  if (buffer == NULL) {
    return true;
  }

  if (length > SIZE_MAX - buffer->length) {
    buffer->failed = true;
    return false;
  }

  size_t next_length = buffer->length + length;
  if (
    next_length > buffer->capacity && !grow_byte_buffer(buffer, next_length)
  ) {
    return false;
  }

  if (length > 0) {
    memcpy(buffer->data + buffer->length, bytes, length);
  }
  buffer->length = next_length;
  return true;
}

static bool append_byte(struct ByteBuffer *buffer, uint8_t byte) {
  return append_bytes(buffer, &byte, 1);
}

static bool
encode_utf8_scalar(int32_t character, uint8_t bytes[4], size_t *length) {
  if (character < 0 || character > 0x10ffff) {
    return false;
  }

  if (character <= 0x7f) {
    bytes[0] = (uint8_t)character;
    *length = 1;
    return true;
  }

  if (character <= 0x7ff) {
    bytes[0] = (uint8_t)(0xc0 | (character >> 6));
    bytes[1] = (uint8_t)(0x80 | (character & 0x3f));
    *length = 2;
    return true;
  }

  if (character >= 0xd800 && character <= 0xdfff) {
    return false;
  }

  if (character <= 0xffff) {
    bytes[0] = (uint8_t)(0xe0 | (character >> 12));
    bytes[1] = (uint8_t)(0x80 | ((character >> 6) & 0x3f));
    bytes[2] = (uint8_t)(0x80 | (character & 0x3f));
    *length = 3;
    return true;
  }

  bytes[0] = (uint8_t)(0xf0 | (character >> 18));
  bytes[1] = (uint8_t)(0x80 | ((character >> 12) & 0x3f));
  bytes[2] = (uint8_t)(0x80 | ((character >> 6) & 0x3f));
  bytes[3] = (uint8_t)(0x80 | (character & 0x3f));
  *length = 4;
  return true;
}

static bool append_codepoint(struct ByteBuffer *buffer, int32_t character) {
  uint8_t bytes[4];
  size_t length;
  return encode_utf8_scalar(character, bytes, &length) &&
    append_bytes(buffer, bytes, length);
}

static bool append_unicode_escape(struct ByteBuffer *buffer, uint32_t value) {
  if (value > 0x10ffff) return true;
  if (value >= 0xd800 && value <= 0xdfff) {
    const uint8_t bytes[] = {
      (uint8_t)(0xe0 | (value >> 12)),
      (uint8_t)(0x80 | ((value >> 6) & 0x3f)),
      (uint8_t)(0x80 | (value & 0x3f)),
    };
    return append_bytes(buffer, bytes, sizeof(bytes));
  }
  return append_codepoint(buffer, (int32_t)value);
}

static bool append_quoted_escape(struct ByteBuffer *buffer, int32_t character) {
  switch (character) {
    case 'a':
      return append_byte(buffer, '\a');
    case 'b':
      return append_byte(buffer, '\b');
    case 'e':
      return append_byte(buffer, 0x1b);
    case 'f':
      return append_byte(buffer, '\f');
    case 'n':
      return append_byte(buffer, '\n');
    case 'r':
      return append_byte(buffer, '\r');
    case 't':
      return append_byte(buffer, '\t');
    case 'v':
      return append_byte(buffer, '\v');
    case '\\':
    case '\'':
    case '"':
      return append_codepoint(buffer, character);
    default:
      return append_byte(buffer, '\\') && append_codepoint(buffer, character);
  }
}

static bool is_horizontal_blank(int32_t character) {
  return character == ' ' || character == '\t';
}

static bool is_one_of(int32_t character, const char *set) {
  return character > 0 &&
    character < 128 &&
    memchr(set, character, strlen(set)) != NULL;
}

static bool is_special_parameter_character(int32_t character) {
  return is_one_of(character, "0*@#?$!-");
}

static bool is_parameter_start_character(int32_t character) {
  return (
    is_name_start_character(character) ||
    is_decimal_digit(character) ||
    is_special_parameter_character(character)
  );
}

static bool is_lowercase_letter(int32_t character) {
  return character >= 'a' && character <= 'z';
}

static bool is_control_operator_start(int32_t character) {
  return is_one_of(character, "&();<>|");
}

static bool is_redirect_operator_suffix(int32_t first, int32_t second) {
  return is_one_of(second, first == '>' ? ">|&" : ">&");
}

static bool accept_character(TSLexer *lexer, enum Token symbol) {
  lexer->advance(lexer, false);
  lexer->mark_end(lexer);
  lexer->result_symbol = (TSSymbol)symbol;
  return true;
}

static void skip_name(TSLexer *lexer) {
  do {
    lexer->advance(lexer, false);
  } while (is_name_character(lexer->lookahead));
}

static void skip_decimal_digits(TSLexer *lexer) {
  while (is_decimal_digit(lexer->lookahead)) {
    lexer->advance(lexer, false);
  }
}

static bool skip_escape_run(TSLexer *lexer) {
  size_t count = 0;
  while (lexer->lookahead == '\\') {
    count += 1;
    lexer->advance(lexer, false);
  }
  bool continuation = count == 1 && lexer->lookahead == '\n';
  if ((count & 1) != 0 && lexer->lookahead != SOURCE_BACKQUOTE_BOUNDARY) {
    lexer->advance(lexer, false);
  }
  return continuation;
}

static bool lexer_at_eof(const TSLexer *lexer) {
  return lexer->lookahead == 0 && lexer->eof(lexer);
}

static bool lexer_at_input_end(const TSLexer *lexer) {
  return lexer_at_eof(lexer) || lexer->lookahead == SOURCE_BACKQUOTE_BOUNDARY;
}

static bool advance_source(TSLexer *lexer, struct ByteBuffer *source) {
  if (source != NULL && !append_codepoint(source, lexer->lookahead)) {
    return false;
  }
  lexer->advance(lexer, false);
  return true;
}

static bool skip_dollar_parameter(TSLexer *lexer, struct ByteBuffer *source) {
  return lexer->lookahead != '$' || advance_source(lexer, source);
}

static bool is_token_delimiter_character(int32_t character) {
  return is_horizontal_blank(character) ||
    character == '\n' ||
    is_control_operator_start(character) ||
    character == SOURCE_BACKQUOTE_BOUNDARY;
}

static bool is_token_delimiter(const TSLexer *lexer) {
  return lexer_at_eof(lexer) || is_token_delimiter_character(lexer->lookahead);
}

static bool pattern_boundary(const TSLexer *lexer, bool parameter) {
  if (!parameter) {
    return is_token_delimiter(lexer);
  }
  return lexer_at_input_end(lexer) || lexer->lookahead == '}';
}

static bool is_quote_or_expansion_start(int32_t character) {
  return is_one_of(character, "'\"$`");
}

static bool is_double_quote_escape(int32_t character) {
  return is_one_of(character, "\\$`\"");
}

struct ValidationToken {
  uint8_t kind;
  uint8_t category;
};

struct ValidationTokenBuffer {
  struct ValidationToken *data;
  size_t length;
  size_t capacity;
};

struct ArithmeticScan {
  struct ValidationTokenBuffer tokens;
  int32_t *source;
  size_t source_length;
  size_t source_capacity;
  struct EmbeddedSkip *embedded;
  char embedded_closer;
  size_t group_depth;
  bool has_expansion;
  bool has_quote;
};

struct AmbiguousSubstitution {
  size_t start;
  size_t end;
  size_t parent;
  size_t next;
  struct Scanner context;
  struct ArithmeticScan scan;
  struct EmbeddedSkip *command;
  size_t command_resume;
  size_t resume;
  enum ArithmeticValidation result;
  bool scan_started;
  bool scan_complete;
  bool raw;
  bool arithmetic;
  bool complete;
};

enum PatternMode {
  PATTERN_WORD,
  PATTERN_FILENAME,
  PATTERN_ASSIGNMENT,
  PATTERN_PARAMETER,
  PATTERN_WORD_TILDE,
  PATTERN_ASSIGNMENT_TILDE,
  PATTERN_PARAMETER_TILDE,
};

#define LOOKAHEAD_END INT32_MIN

struct LookaheadCharacter {
  int32_t value;
  size_t substitution;
  size_t view;
  size_t logical_position;
  size_t raw_cut;
  size_t next;
  size_t fork;
};

struct LookaheadView {
  struct LogicalLexer *input;
  size_t parent;
  size_t inherited;
  size_t suffix_count;
  size_t entry;
  size_t next;
};

struct LookaheadLexer {
  TSLexer lexer;
  TSLexer *source;
  struct LookaheadCharacter *characters;
  size_t length;
  size_t capacity;
  size_t position;
  struct LookaheadView *views;
  size_t view_count;
  size_t view_capacity;
  struct AmbiguousSubstitution *substitutions;
  size_t substitution_count;
  size_t substitution_capacity;
  size_t requested;
  size_t active;
  bool failed;
};

static void lookahead_fail(struct LookaheadLexer *lookahead) {
  lookahead->failed = true;
  lookahead->lexer.lookahead = 0;
  if (
    lookahead->source != NULL && lookahead->source->advance == logical_advance
  ) {
    ((struct LogicalLexer *)lookahead->source)->native->failed = true;
  }
}

static void lookahead_seek(struct LookaheadLexer *lookahead, size_t position) {
  lookahead->position = position;
  if (lookahead->failed) {
    return;
  }
  int32_t character = lookahead->characters[position].value;
  lookahead->lexer.lookahead = character == LOOKAHEAD_END ? 0 : character;
}

static bool lookahead_append(struct LookaheadLexer *lookahead, size_t view) {
  struct LogicalLexer *input = lookahead->views[view].input;
  if (input->result == SOURCE_FAILURE) {
    lookahead_fail(lookahead);
    return false;
  }
  struct LookaheadCharacter *characters = source_grow(
    lookahead->characters,
    &lookahead->capacity,
    lookahead->length,
    sizeof(struct LookaheadCharacter)
  );
  if (characters == NULL) {
    lookahead_fail(lookahead);
    return false;
  }
  lookahead->characters = characters;
  lookahead->characters[lookahead->length++] = (struct LookaheadCharacter){
    .value =
      lexer_at_eof(&input->lexer) ? LOOKAHEAD_END : input->lexer.lookahead,
    .substitution = SIZE_MAX,
    .view = view,
    .logical_position = input->result == SOURCE_CHARACTER
      ? input->cursor.logical_position - 1
      : input->cursor.logical_position,
    .raw_cut = input->consumed,
    .next = SIZE_MAX,
    .fork = SIZE_MAX,
  };
  return true;
}

static struct LogicalLexer *
lookahead_restore(struct LookaheadLexer *lookahead) {
  const struct LookaheadCharacter *character =
    &lookahead->characters[lookahead->position];
  struct LogicalLexer *input = lookahead->views[character->view].input;
  input->cursor.logical_position = character->logical_position;
  input->consumed = character->raw_cut;
  logical_load(input);
  if (input->result == SOURCE_FAILURE) {
    lookahead_fail(lookahead);
  }
  return input;
}

static void lookahead_advance(TSLexer *lexer, bool skip) {
  struct LookaheadLexer *lookahead = (struct LookaheadLexer *)lexer;
  if (lookahead->failed) {
    return;
  }
  if (lookahead->length == 0 && !lookahead_append(lookahead, 0)) {
    return;
  }
  size_t position = lookahead->position;
  size_t next = lookahead->characters[position].next;
  if (next == SIZE_MAX) {
    struct LogicalLexer *input = lookahead_restore(lookahead);
    if (lexer_at_eof(&input->lexer)) {
      return;
    }
    input->lexer.advance(&input->lexer, skip);
    next = lookahead->length;
    if (!lookahead_append(lookahead, lookahead->characters[position].view)) {
      return;
    }
    lookahead->characters[position].next = next;
  }
  lookahead_seek(lookahead, next);
}

static void lookahead_mark_end(TSLexer *lexer) {
  struct LookaheadLexer *lookahead = (struct LookaheadLexer *)lexer;
  if (!lookahead->failed) {
    struct LogicalLexer *input = lookahead->views[0].input;
    input->mark = lookahead->length == 0
      ? input->consumed
      : lookahead->characters[lookahead->position].raw_cut;
  }
}

static bool lookahead_eof(const TSLexer *lexer) {
  const struct LookaheadLexer *lookahead = (const struct LookaheadLexer *)lexer;
  return lookahead->failed ||
    (lookahead->length == 0
        ? lexer_at_eof(lookahead->source)
        : lookahead->characters[lookahead->position].value == LOOKAHEAD_END);
}

static bool lookahead_has_failed(const TSLexer *lexer) {
  return lexer->advance == lookahead_advance &&
    ((const struct LookaheadLexer *)lexer)->failed;
}

static bool lookahead_is_pending(const TSLexer *lexer) {
  const struct LookaheadLexer *lookahead = (const struct LookaheadLexer *)lexer;
  return lookahead->failed || lookahead->requested != SIZE_MAX;
}

static struct LogicalLexer *lookahead_input(TSLexer *lexer) {
  if (lexer->advance == logical_advance) {
    return (struct LogicalLexer *)lexer;
  }
  if (lexer->advance != lookahead_advance) {
    return NULL;
  }
  struct LookaheadLexer *lookahead = (struct LookaheadLexer *)lexer;
  if (lookahead->length == 0 && !lookahead_append(lookahead, 0)) {
    return NULL;
  }
  return lookahead_restore(lookahead);
}

static bool stage_matches(
  const struct SourceStage *existing,
  const struct SourceStage *wanted
) {
  return existing->kind == wanted->kind &&
    existing->disabled == wanted->disabled &&
    existing->quoted == wanted->quoted &&
    existing->stripping_tabs == wanted->stripping_tabs &&
    existing->at_line_start == wanted->at_line_start;
}

static size_t lookahead_find_view(
  const struct LookaheadLexer *lookahead,
  size_t position,
  size_t raw_cut,
  size_t inherited,
  const struct SourceStage *suffix,
  size_t suffix_count
) {
  for (
    size_t index = lookahead->characters[position].fork; index != SIZE_MAX;
    index = lookahead->views[index].next
  ) {
    const struct LookaheadView *view = &lookahead->views[index];
    if (
      view->inherited != inherited ||
      view->suffix_count != suffix_count ||
      lookahead->characters[view->entry].raw_cut != raw_cut
    ) {
      continue;
    }
    bool matches = true;
    for (size_t stage = 0; stage < suffix_count; stage += 1) {
      matches = matches &&
        stage_matches(
          &view->input->cursor.initial[inherited + stage],
          &suffix[stage]
        );
    }
    if (matches) {
      return index;
    }
  }
  return SIZE_MAX;
}

static bool lookahead_set_stages_at(
  TSLexer *lexer,
  size_t raw_cut,
  size_t inherited,
  const struct SourceStage *suffix,
  size_t suffix_count
) {
  if (lexer->advance == logical_advance) {
    if (((struct LogicalLexer *)lexer)->consumed != raw_cut) {
      return false;
    }
    return logical_replace_view(
      (struct LogicalLexer *)lexer,
      inherited,
      suffix,
      suffix_count
    );
  }
  if (lexer->advance != lookahead_advance) {
    return false;
  }
  struct LookaheadLexer *lookahead = (struct LookaheadLexer *)lexer;
  struct LogicalLexer *parent = lookahead_input(lexer);
  if (parent == NULL) {
    return false;
  }
  while (parent->base + parent->cursor.raw_count < raw_cut) {
    int32_t value;
    if (
      logical_read(parent, &value) != SOURCE_CHARACTER ||
      !source_feed(&parent->cursor, value)
    ) {
      lookahead_fail(lookahead);
      return false;
    }
  }
  size_t position = lookahead->position;
  size_t existing = lookahead_find_view(
    lookahead,
    position,
    raw_cut,
    inherited,
    suffix,
    suffix_count
  );
  if (existing != SIZE_MAX) {
    lookahead_seek(lookahead, lookahead->views[existing].entry);
    return true;
  }
  struct LogicalLexer *input = ts_malloc(sizeof(*input));
  if (input == NULL) {
    lookahead_fail(lookahead);
    return false;
  }
  if (!logical_fork(input, parent, raw_cut, inherited, suffix, suffix_count)) {
    ts_free(input);
    lookahead_fail(lookahead);
    return false;
  }
  struct LookaheadView *views = source_grow(
    lookahead->views,
    &lookahead->view_capacity,
    lookahead->view_count,
    sizeof(*views)
  );
  if (views == NULL) {
    logical_clear(input);
    ts_free(input);
    lookahead_fail(lookahead);
    return false;
  }
  lookahead->views = views;
  size_t index = lookahead->view_count++;
  size_t entry = lookahead->length;
  lookahead->views[index] = (struct LookaheadView){
    .input = input,
    .parent = lookahead->characters[position].view,
    .inherited = inherited,
    .suffix_count = suffix_count,
    .entry = entry,
    .next = lookahead->characters[position].fork,
  };
  lookahead->characters[position].fork = index;
  if (!lookahead_append(lookahead, index)) {
    return false;
  }
  lookahead_seek(lookahead, entry);
  return true;
}

static bool lookahead_set_stages(
  TSLexer *lexer,
  size_t inherited,
  const struct SourceStage *suffix,
  size_t suffix_count
) {
  struct LogicalLexer *input = lookahead_input(lexer);
  return input != NULL &&
    lookahead_set_stages_at(
      lexer,
      input->consumed,
      inherited,
      suffix,
      suffix_count
    );
}

static bool lookahead_local_policy(TSLexer *lexer, bool disabled) {
  struct LogicalLexer *input = lookahead_input(lexer);
  if (input == NULL || input->cursor.stage_count == 0) {
    return false;
  }
  size_t local = input->cursor.stage_count - 1;
  if (input->cursor.initial[local].kind != SOURCE_REMOVE_CONTINUATIONS) {
    return false;
  }
  if (input->cursor.initial[local].disabled == disabled) {
    return true;
  }
  struct SourceStage stage = source_stage(SOURCE_REMOVE_CONTINUATIONS);
  stage.disabled = disabled;
  return lookahead_set_stages(lexer, local, &stage, 1);
}

static bool lookahead_restart_continuations(TSLexer *lexer) {
  struct LogicalLexer *input = lookahead_input(lexer);
  if (input == NULL || input->cursor.stage_count == 0) {
    return false;
  }
  size_t local = input->cursor.stage_count - 1;
  const struct SourceStage *current = &input->cursor.initial[local];
  if (current->kind != SOURCE_REMOVE_CONTINUATIONS) {
    return false;
  }
  if (current->disabled || lexer->lookahead != '\\') {
    return true;
  }
  struct SourceStage stage = source_stage(SOURCE_REMOVE_CONTINUATIONS);
  return lookahead_set_stages(lexer, local, &stage, 1);
}

static bool lookahead_local_disabled(TSLexer *lexer) {
  struct LogicalLexer *input = lookahead_input(lexer);
  return input != NULL &&
    input->cursor.stage_count > 0 &&
    input->cursor.initial[input->cursor.stage_count - 1].disabled;
}

static bool advance_to_comment_end(TSLexer *lexer) {
  bool disabled = lookahead_local_disabled(lexer);
  if (lexer->lookahead != '#') {
    return false;
  }
  lexer->advance(lexer, false);
  if (!lookahead_local_policy(lexer, true)) {
    return false;
  }
  while (!lexer_at_input_end(lexer) && lexer->lookahead != '\n') {
    lexer->advance(lexer, false);
  }
  return lookahead_local_policy(lexer, disabled);
}

struct LookaheadContext {
  size_t stage_count;
  bool local_disabled;
};

static bool lookahead_backquote_begin(
  TSLexer *lexer,
  bool quoted,
  struct LookaheadContext *context
) {
  struct LogicalLexer *input = lookahead_input(lexer);
  if (input == NULL || input->cursor.stage_count == 0) {
    return false;
  }
  size_t count = input->cursor.stage_count;
  *context = (struct LookaheadContext){
    .stage_count = count,
    .local_disabled = input->cursor.initial[count - 1].disabled,
  };
  struct SourceStage stages[3];
  backquote_stages(quoted, stages);
  return lookahead_set_stages(lexer, count - 1, stages, 3);
}

static bool
lookahead_context_end(TSLexer *lexer, const struct LookaheadContext *context) {
  struct SourceStage stage = source_stage(SOURCE_REMOVE_CONTINUATIONS);
  stage.disabled = context->local_disabled;
  return lookahead_set_stages(lexer, context->stage_count - 1, &stage, 1);
}

static void complete_ambiguous_substitutions(struct LookaheadLexer *lookahead);

static const struct AmbiguousSubstitution *
request_ambiguous_substitution(struct LookaheadLexer *lookahead, size_t index) {
  if (lookahead->active != SIZE_MAX) {
    lookahead->requested = index;
    return NULL;
  }
  size_t position = lookahead->position;
  lookahead->active = index;
  complete_ambiguous_substitutions(lookahead);
  lookahead_seek(lookahead, position);
  return lookahead->failed ? NULL : &lookahead->substitutions[index];
}

static const struct AmbiguousSubstitution *
lookup_ambiguous_substitution(const struct Scanner *scanner, TSLexer *lexer) {
  struct LookaheadLexer *lookahead = (struct LookaheadLexer *)lexer;
  if (lookahead->length == 0 && !lookahead_append(lookahead, 0)) {
    return NULL;
  }
  for (
    size_t index = lookahead->characters[lookahead->position].substitution;
    index != SIZE_MAX;
    index = lookahead->substitutions[index].next
  ) {
    struct AmbiguousSubstitution *substitution =
      &lookahead->substitutions[index];
    if (
      substitution->start == lookahead->position &&
      substitution->raw == (scanner == NULL) &&
      (scanner == NULL ||
        (substitution->context.backquote_depth == scanner->backquote_depth))
    ) {
      if (!substitution->complete) {
        return request_ambiguous_substitution(lookahead, index);
      }
      return substitution;
    }
  }
  struct AmbiguousSubstitution *substitutions = source_grow(
    lookahead->substitutions,
    &lookahead->substitution_capacity,
    lookahead->substitution_count,
    sizeof(struct AmbiguousSubstitution)
  );
  if (substitutions == NULL) {
    lookahead_fail(lookahead);
    return NULL;
  }
  lookahead->substitutions = substitutions;
  size_t index = lookahead->substitution_count++;
  lookahead->substitutions[index] = (struct AmbiguousSubstitution){
    .start = lookahead->position,
    .parent = lookahead->active,
    .next = lookahead->characters[lookahead->position].substitution,
    .context = scanner == NULL ? (struct Scanner){0} : *scanner,
    .raw = scanner == NULL,
  };
  lookahead->characters[lookahead->position].substitution = index;
  return request_ambiguous_substitution(lookahead, index);
}

static enum ArithmeticValidation
skip_ambiguous_substitution(const struct Scanner *scanner, TSLexer *lexer) {
  const struct AmbiguousSubstitution *substitution =
    lookup_ambiguous_substitution(scanner, lexer);
  if (substitution == NULL) {
    return ARITHMETIC_VALIDATION_INVALID;
  }
  enum ArithmeticValidation result = substitution->result;
  lookahead_seek((struct LookaheadLexer *)lexer, substitution->end);
  return result;
}

enum DelimiterQuote {
  DELIMITER_UNQUOTED,
  DELIMITER_SINGLE_QUOTED,
  DELIMITER_DOUBLE_QUOTED,
  DELIMITER_PARAMETER_DOUBLE_QUOTED,
  DELIMITER_ARITHMETIC,
  DELIMITER_DOLLAR_SINGLE_QUOTED,
};

enum ParameterQuoteState {
  PARAMETER_QUOTE_START,
  PARAMETER_QUOTE_NAME,
  PARAMETER_QUOTE_POSITIONAL,
  PARAMETER_QUOTE_OPERATOR,
  PARAMETER_QUOTE_WORD,
  PARAMETER_QUOTE_PATTERN,
};

static enum ParameterQuoteState
parameter_quote_state_after(enum ParameterQuoteState state, int32_t character) {
  switch (state) {
    case PARAMETER_QUOTE_START:
      if (is_name_start_character(character)) {
        return PARAMETER_QUOTE_NAME;
      }
      if (is_decimal_digit(character)) {
        return PARAMETER_QUOTE_POSITIONAL;
      }
      return is_special_parameter_character(character)
        ? PARAMETER_QUOTE_OPERATOR
        : PARAMETER_QUOTE_WORD;
    case PARAMETER_QUOTE_NAME:
      if (is_name_character(character)) {
        return state;
      }
      break;
    case PARAMETER_QUOTE_POSITIONAL:
      if (is_decimal_digit(character)) {
        return state;
      }
      break;
    case PARAMETER_QUOTE_OPERATOR:
      break;
    case PARAMETER_QUOTE_WORD:
    case PARAMETER_QUOTE_PATTERN:
      return state;
  }
  return character == '#' || character == '%' ? PARAMETER_QUOTE_PATTERN
                                              : PARAMETER_QUOTE_WORD;
}

enum DelimiterGroupKind {
  DELIMITER_GROUP_PARAMETER,
  DELIMITER_GROUP_DOUBLE_QUOTE,
  DELIMITER_GROUP_COMMAND,
  DELIMITER_GROUP_ARITHMETIC,
  DELIMITER_GROUP_ARITHMETIC_PAREN,
  DELIMITER_GROUP_BACKQUOTE,
};

struct CommandWord {
  char text[6];
  uint8_t length;
  bool active;
  bool candidate;
  bool digits;
  bool name;
};

enum CommandPosition {
  COMMAND_POSITION_START,
  COMMAND_POSITION_WORD,
  COMMAND_POSITION_CLOSED,
  COMMAND_POSITION_FOR_NAME,
  COMMAND_POSITION_FOR_IN,
};

struct CommandTracker {
  struct CommandWord word;
  enum CommandPosition position;
  bool redirect_operand;
  bool function_name;
};

struct DelimiterGroupFrame {
  int32_t closing;
  enum DelimiterGroupKind kind;
  enum DelimiterQuote parent_quote;
  bool keeps_backslash;
};

struct DelimiterGroupBuffer {
  struct DelimiterGroupFrame *data;
  size_t length;
  size_t capacity;
  bool failed;
};

enum CaseTrackerState {
  CASE_TRACKER_EXPECT_WORD,
  CASE_TRACKER_EXPECT_IN,
  CASE_TRACKER_EXPECT_PATTERN,
  CASE_TRACKER_IN_PATTERN,
  CASE_TRACKER_BODY,
};

struct CaseTracker {
  size_t depth;
  uint8_t state;
};

static bool case_tracker_in_pattern(uint8_t state) {
  return (
    state == CASE_TRACKER_EXPECT_PATTERN || state == CASE_TRACKER_IN_PATTERN
  );
}

struct CaseTrackerBuffer {
  struct CaseTracker *data;
  size_t length;
  size_t capacity;
  bool failed;
};

static struct CaseTracker *
active_case_tracker(const struct CaseTrackerBuffer *cases, size_t depth) {
  if (cases->length == 0) {
    return NULL;
  }
  struct CaseTracker *tracker = &cases->data[cases->length - 1];
  return tracker->depth == depth ? tracker : NULL;
}

static void
pop_case_trackers_at_depth(struct CaseTrackerBuffer *cases, size_t depth) {
  while (cases->length > 0 && cases->data[cases->length - 1].depth >= depth) {
    cases->length -= 1;
  }
}

enum CaseWordKind {
  CASE_WORD_GENERIC,
  CASE_WORD_IN,
  CASE_WORD_ESAC,
  CASE_WORD_CASE,
  CASE_WORD_FOR,
  CASE_WORD_DO,
  CASE_WORD_COMMAND_CLOSE,
  CASE_WORD_COMMAND_PREFIX,
};

static enum CaseWordKind classify_case_word(const char *word) {
  if (strcmp(word, "in") == 0) {
    return CASE_WORD_IN;
  }
  if (strcmp(word, "esac") == 0) {
    return CASE_WORD_ESAC;
  }
  if (strcmp(word, "case") == 0) {
    return CASE_WORD_CASE;
  }
  if (strcmp(word, "for") == 0) {
    return CASE_WORD_FOR;
  }
  if (strcmp(word, "do") == 0) {
    return CASE_WORD_DO;
  }
  if (
    strcmp(word, "fi") == 0 ||
    strcmp(word, "done") == 0 ||
    strcmp(word, "}") == 0
  ) {
    return CASE_WORD_COMMAND_CLOSE;
  }

  static const char *const COMMAND_PREFIXES[] = {
    "!",
    "{",
    "if",
    "then",
    "elif",
    "else",
    "while",
    "until",
  };
  for (
    size_t index = 0;
    index < sizeof(COMMAND_PREFIXES) / sizeof(COMMAND_PREFIXES[0]);
    index += 1
  ) {
    if (strcmp(word, COMMAND_PREFIXES[index]) == 0) {
      return CASE_WORD_COMMAND_PREFIX;
    }
  }
  return CASE_WORD_GENERIC;
}

enum CaseTrackerNote {
  CASE_TRACKER_NOTE_WORD,
  CASE_TRACKER_NOTE_COMMAND_PREFIX,
  CASE_TRACKER_NOTE_END,
  CASE_TRACKER_NOTE_BEGIN,
};

static enum CaseTrackerNote case_tracker_note_word(
  struct CaseTracker *tracker,
  enum CaseWordKind kind,
  bool at_command_start
) {
  if (tracker != NULL && tracker->state != CASE_TRACKER_BODY) {
    switch (tracker->state) {
      case CASE_TRACKER_EXPECT_WORD:
        tracker->state = CASE_TRACKER_EXPECT_IN;
        break;
      case CASE_TRACKER_EXPECT_IN:
        if (kind == CASE_WORD_IN) {
          tracker->state = CASE_TRACKER_EXPECT_PATTERN;
        }
        break;
      case CASE_TRACKER_EXPECT_PATTERN:
        if (kind == CASE_WORD_ESAC) {
          return CASE_TRACKER_NOTE_END;
        }
        tracker->state = CASE_TRACKER_IN_PATTERN;
        break;
      default:
        break;
    }
    return CASE_TRACKER_NOTE_WORD;
  }

  if (!at_command_start) {
    return CASE_TRACKER_NOTE_WORD;
  }
  if (kind == CASE_WORD_ESAC && tracker != NULL) {
    return CASE_TRACKER_NOTE_END;
  }
  if (kind == CASE_WORD_COMMAND_PREFIX || kind == CASE_WORD_DO) {
    return CASE_TRACKER_NOTE_COMMAND_PREFIX;
  }
  if (kind == CASE_WORD_CASE) {
    return CASE_TRACKER_NOTE_BEGIN;
  }
  return CASE_TRACKER_NOTE_WORD;
}

static bool append_case_tracker(struct CaseTrackerBuffer *cases, size_t depth) {
  struct CaseTracker *data = source_grow(
    cases->data,
    &cases->capacity,
    cases->length,
    sizeof(struct CaseTracker)
  );
  if (data == NULL) {
    cases->failed = true;
    return false;
  }
  cases->data = data;
  cases->data[cases->length] = (struct CaseTracker){
    .depth = depth,
    .state = CASE_TRACKER_EXPECT_WORD,
  };
  cases->length += 1;
  return true;
}

static bool delimiter_quote_is_double(enum DelimiterQuote quote) {
  return quote == DELIMITER_DOUBLE_QUOTED ||
    quote == DELIMITER_PARAMETER_DOUBLE_QUOTED ||
    quote == DELIMITER_ARITHMETIC;
}

static bool push_delimiter_group(
  struct DelimiterGroupBuffer *groups,
  int32_t closing,
  enum DelimiterGroupKind kind,
  enum DelimiterQuote parent_quote
) {
  if (groups->length >= SCANNER_STATE_CAPACITY) {
    groups->failed = true;
    return false;
  }
  struct DelimiterGroupFrame *data = source_grow(
    groups->data,
    &groups->capacity,
    groups->length,
    sizeof(struct DelimiterGroupFrame)
  );
  if (data == NULL) {
    groups->failed = true;
    return false;
  }
  groups->data = data;
  groups->data[groups->length] = (struct DelimiterGroupFrame){
    .closing = closing,
    .kind = kind,
    .parent_quote = parent_quote,
    .keeps_backslash = kind == DELIMITER_GROUP_COMMAND ||
      kind == DELIMITER_GROUP_BACKQUOTE ||
      (kind == DELIMITER_GROUP_PARAMETER &&
        (delimiter_quote_is_double(parent_quote) ||
          (groups->length > 0 &&
            groups->data[groups->length - 1].keeps_backslash))),
  };
  groups->length += 1;
  return true;
}

static bool is_delimiter_word_character(int32_t character) {
  return (
    (character >= 'A' && character <= 'Z') ||
    (character >= 'a' && character <= 'z') ||
    (character >= '0' && character <= '9') ||
    character == '_' ||
    character == '!' ||
    character == '{' ||
    character == '}'
  );
}

static void reset_command_word(struct CommandWord *word) {
  word->length = 0;
  word->active = false;
  word->candidate = true;
  word->digits = true;
  word->name = true;
}

static void reset_command_position(
  struct CommandTracker *command,
  enum CommandPosition position
) {
  reset_command_word(&command->word);
  command->position = position;
  command->redirect_operand = false;
  command->function_name = false;
}

static bool finish_command_word(
  struct CaseTrackerBuffer *cases,
  size_t depth,
  struct CommandTracker *command,
  bool before_redirect
) {
  struct CommandWord *word = &command->word;
  if (!word->active) {
    reset_command_word(word);
    return true;
  }
  if (word->digits && before_redirect) {
    reset_command_word(word);
    return true;
  }
  command->function_name = false;
  if (command->redirect_operand) {
    command->redirect_operand = false;
    reset_command_word(word);
    return true;
  }

  char text[sizeof(word->text) + 1] = {0};
  if (word->candidate) {
    memcpy(text, word->text, word->length);
  }
  enum CaseWordKind kind =
    word->candidate ? classify_case_word(text) : CASE_WORD_GENERIC;
  struct CaseTracker *tracker = active_case_tracker(cases, depth);
  bool in_case_header = tracker != NULL && tracker->state != CASE_TRACKER_BODY;
  enum CommandPosition position = command->position;
  bool at_command_start =
    position == COMMAND_POSITION_START || position == COMMAND_POSITION_CLOSED;
  command->position = COMMAND_POSITION_WORD;
  switch (case_tracker_note_word(tracker, kind, at_command_start)) {
    case CASE_TRACKER_NOTE_COMMAND_PREFIX:
      command->position = COMMAND_POSITION_START;
      break;
    case CASE_TRACKER_NOTE_END:
      cases->length -= 1;
      command->position = COMMAND_POSITION_CLOSED;
      break;
    case CASE_TRACKER_NOTE_BEGIN:
      if (!append_case_tracker(cases, depth)) {
        return false;
      }
      break;
    default:
      if (in_case_header) {
        break;
      }
      if (position == COMMAND_POSITION_FOR_NAME) {
        command->position = COMMAND_POSITION_FOR_IN;
      } else if (position == COMMAND_POSITION_FOR_IN) {
        if (kind == CASE_WORD_DO) {
          command->position = COMMAND_POSITION_START;
        }
      } else if (at_command_start) {
        if (kind == CASE_WORD_FOR) {
          command->position = COMMAND_POSITION_FOR_NAME;
        } else if (kind == CASE_WORD_COMMAND_CLOSE) {
          command->position = COMMAND_POSITION_CLOSED;
        } else {
          command->function_name = word->name;
        }
      }
      break;
  }
  reset_command_word(word);
  return true;
}

static void begin_command_redirect(struct CommandTracker *command) {
  if (command->position != COMMAND_POSITION_CLOSED) {
    command->position = COMMAND_POSITION_WORD;
  }
  command->redirect_operand = true;
  command->function_name = false;
}

static void
track_command_word_character(struct CommandWord *word, int32_t character) {
  if (!word->active) {
    reset_command_word(word);
    word->name = is_name_start_character(character);
    word->active = true;
  } else if (!is_name_character(character)) {
    word->name = false;
  }
  if (!is_decimal_digit(character)) {
    word->digits = false;
  }

  if (!is_delimiter_word_character(character)) {
    word->candidate = false;
    return;
  }

  if (word->length < sizeof(word->text)) {
    word->text[word->length] = (char)character;
    word->length += 1;
  } else {
    word->candidate = false;
  }
}

static uint8_t hexadecimal_value(int32_t character) {
  if (character >= '0' && character <= '9') {
    return (uint8_t)(character - '0');
  }

  if (character >= 'A' && character <= 'F') {
    return (uint8_t)(character - 'A' + 10);
  }

  return (uint8_t)(character - 'a' + 10);
}

static bool defined_control_escape_byte(int32_t character, uint8_t *value) {
  if (character >= 'a' && character <= 'z') {
    *value = (uint8_t)(character - 'a' + 1);
    return true;
  }
  if (character >= 'A' && character <= 'Z') {
    *value = (uint8_t)(character - 'A' + 1);
    return true;
  }

  switch (character) {
    case '[':
      *value = 0x1b;
      return true;
    case '\\':
      *value = 0x1c;
      return true;
    case ']':
      *value = 0x1d;
      return true;
    case '^':
      *value = 0x1e;
      return true;
    case '_':
      *value = 0x1f;
      return true;
    case '?':
      *value = 0x7f;
      return true;
    default:
      return false;
  }
}

static bool
append_control_escape(struct ByteBuffer *buffer, int32_t character) {
  uint8_t bytes[4];
  size_t length = 1;
  if (!defined_control_escape_byte(character, bytes)) {
    if (!encode_utf8_scalar(character, bytes, &length)) {
      return false;
    }
    bytes[0] = bytes[0] < 0x40 ? bytes[0] | 0x40 : bytes[0] & 0x1f;
  }
  return append_bytes(buffer, bytes, length);
}

static bool
scan_dollar_single_quote_escape(TSLexer *lexer, struct ByteBuffer *delimiter) {
  int32_t character = lexer->lookahead;
  if (lexer_at_eof(lexer)) {
    return false;
  }

  if (character == 'x' || character == 'u' || character == 'U') {
    unsigned limit = character == 'x' ? 2 : character == 'u' ? 4 : 8;
    lexer->advance(lexer, false);
    uint32_t value = 0;
    for (
      unsigned digits = 0;
      digits < limit && is_hexadecimal_digit(lexer->lookahead);
      digits += 1
    ) {
      value = (value << 4) | hexadecimal_value(lexer->lookahead);
      lexer->advance(lexer, false);
    }
    return character == 'x' ? append_byte(delimiter, (uint8_t)value)
                            : append_unicode_escape(delimiter, value);
  }

  if (character >= '0' && character <= '7') {
    uint8_t value = 0;
    uint8_t digits = 0;
    while (digits < 3 && lexer->lookahead >= '0' && lexer->lookahead <= '7') {
      value = (uint8_t)((value << 3) | (lexer->lookahead - '0'));
      digits += 1;
      lexer->advance(lexer, false);
    }
    return append_byte(delimiter, value);
  }

  if (character == 'c') {
    lexer->advance(lexer, false);
    if (lexer_at_eof(lexer)) {
      return false;
    }

    if (lexer->lookahead == '\\') {
      lexer->advance(lexer, false);
      if (lexer->lookahead != '\\') {
        return false;
      }
      lexer->advance(lexer, false);
      return append_control_escape(delimiter, '\\');
    }

    int32_t control_character = lexer->lookahead;
    lexer->advance(lexer, false);
    return append_control_escape(delimiter, control_character);
  }

  lexer->advance(lexer, false);
  return append_quoted_escape(delimiter, character);
}

enum HereDocumentLineKind {
  HERE_DOCUMENT_LINE_DELIMITER,
  HERE_DOCUMENT_LINE_LAYOUT,
  HERE_DOCUMENT_LINE_CONTENT,
  HERE_DOCUMENT_LINE_END_OF_INPUT,
  HERE_DOCUMENT_LINE_INVALID,
};

struct CommandStart {
  int32_t first_character;
  int32_t second_character;
  char first_word[6];
  bool first_is_delimited;
  bool first_word_is_reserved_candidate;
};

static bool match_here_document_delimiter_character(
  const struct HereDocument *document,
  size_t *offset,
  int32_t character
) {
  uint8_t bytes[4];
  size_t length;
  if (
    !encode_utf8_scalar(character, bytes, &length) ||
    length > document->delimiter_length - *offset ||
    memcmp(document->delimiter + *offset, bytes, length) != 0
  ) {
    return false;
  }
  *offset += length;
  return true;
}

struct HereDocumentBoundary {
  struct LogicalLexer view;
  struct HereDocument document;
  size_t context;
  size_t frame;
  size_t end;
  bool at_line_start;
  bool matched;
};

struct HereDocumentInput {
  struct HereDocumentBoundary *boundaries;
  size_t count;
  struct HereDocumentBoundary *end;
};

static void here_document_input_clear(struct HereDocumentInput *input) {
  for (size_t index = 0; index < input->count; index += 1) {
    logical_clear(&input->boundaries[index].view);
    clear_document(&input->boundaries[index].document);
  }
  ts_free(input->boundaries);
  *input = (struct HereDocumentInput){0};
}

static bool here_document_input_init(
  struct HereDocumentInput *input,
  struct NativeInput *native,
  const struct Scanner *scanner
) {
  *input = (struct HereDocumentInput){0};
  if (scanner->active_frame.count == 0 && scanner->suspended_frame_count == 0) {
    return true;
  }
  if (scanner->suspended_frame_count >= SIZE_MAX / sizeof(*input->boundaries)) {
    return false;
  }
  input->boundaries =
    ts_calloc(scanner->suspended_frame_count + 1, sizeof(*input->boundaries));
  if (input->boundaries == NULL) {
    return false;
  }
  size_t frame = 0;
  for (size_t index = 0; index < scanner->context_count; index += 1) {
    const struct SourceContext *context = &scanner->contexts[index];
    if (!is_here_document_context(context->opener)) {
      continue;
    }
    size_t document_frame = frame++;
    const struct HereDocument *document;
    if (document_frame < scanner->suspended_frame_count) {
      document = scanner->suspended_frames[document_frame].documents;
    } else if (
      document_frame == scanner->suspended_frame_count &&
      scanner->active_frame.count > 0
    ) {
      document = scanner->active_frame.documents;
    } else {
      goto failure;
    }
    if (document->ending) {
      continue;
    }
    struct SourceSnapshot snapshot = scanner->source;
    snapshot.stage_count = context->stage_count + 2;
    if (snapshot.stage_count > scanner->source.stage_count) {
      goto failure;
    }
    struct HereDocumentBoundary *boundary = &input->boundaries[input->count++];
    boundary->context = index;
    boundary->frame = document_frame;
    if (
      !copy_document(document, &boundary->document) ||
      !logical_init_at(
        &boundary->view,
        native,
        &snapshot,
        0,
        snapshot.stage_count,
        false
      )
    ) {
      goto failure;
    }
    boundary->at_line_start =
      snapshot.stages[snapshot.stage_count - 1].at_line_start &&
      !boundary->view.skipped_pending;
  }
  return true;

failure:
  here_document_input_clear(input);
  return false;
}

static bool logical_source_eof(const struct LogicalLexer *input) {
  return input != NULL &&
    input->result == SOURCE_END &&
    input->read_position == input->native->count &&
    input->native->lexer->eof(input->native->lexer);
}

static bool match_here_document_line(
  struct LogicalLexer *view,
  const struct HereDocument *document
) {
  int64_t start = (int64_t)(view->consumed - view->base);
  int64_t first = view->character.origin.start;
  size_t offset = 0;
  while (!lexer_at_input_end(&view->lexer) && view->lexer.lookahead != '\n') {
    if (!match_here_document_delimiter_character(
          document,
          &offset,
          view->lexer.lookahead
        )) {
      return false;
    }
    view->lexer.advance(&view->lexer, false);
  }
  if (
    offset != document->delimiter_length ||
    (view->lexer.lookahead != '\n' && !(offset > 0 && logical_source_eof(view)))
  ) {
    return false;
  }

  const struct SourceCursor *cursor = &view->cursor;
  size_t tabs = cursor->stage_count - 1;
  bool continued = false;
  for (size_t index = cursor->removal_count; index > 0; index -= 1) {
    const struct SourceRemoval *removal = &cursor->removals[index - 1];
    if (removal->origin.start < start) break;
    if (removal->stage == tabs - 1) {
      if (removal->origin.start >= first) return false;
      continued = true;
    } else if (removal->stage == tabs && continued) {
      return false;
    }
  }
  return true;
}

static enum SourceResult here_document_boundary_read(
  struct HereDocumentBoundary *bound,
  size_t position
) {
  struct LogicalLexer *view = &bound->view;
  while (!bound->matched && position >= view->consumed) {
    if (view->result == SOURCE_FAILURE) {
      return SOURCE_FAILURE;
    }
    if (bound->at_line_start) {
      size_t start = view->consumed;
      if (match_here_document_line(view, &bound->document)) {
        bound->end = start;
        bound->matched = true;
        break;
      }
      if (view->result == SOURCE_FAILURE) {
        return SOURCE_FAILURE;
      }
      bound->at_line_start = false;
      if (position < view->consumed) {
        break;
      }
    }
    if (
      view->result == SOURCE_END ||
      view->lexer.lookahead == SOURCE_BACKQUOTE_BOUNDARY
    ) {
      break;
    }
    bound->at_line_start = view->lexer.lookahead == '\n';
    view->lexer.advance(&view->lexer, false);
  }
  return bound->matched && position >= bound->end ? SOURCE_END
                                                  : SOURCE_CHARACTER;
}

static enum SourceResult
here_document_input_read(void *payload, size_t position) {
  struct HereDocumentInput *input = payload;
  for (size_t index = 0; index < input->count; index += 1) {
    struct HereDocumentBoundary *bound = &input->boundaries[index];
    enum SourceResult result = here_document_boundary_read(bound, position);
    if (result != SOURCE_CHARACTER) {
      if (result == SOURCE_END) {
        input->end = bound;
      }
      return result;
    }
  }
  return SOURCE_CHARACTER;
}

static bool here_document_source_view(
  struct LogicalLexer *view,
  struct LogicalLexer *input,
  const struct Scanner *scanner,
  const struct HereDocument *document
) {
  if (input == NULL || input->cursor.stage_count == 0) {
    return false;
  }
  if (
    scanner != NULL &&
    scanner->active_frame.count > 0 &&
    document == &scanner->active_frame.documents[0]
  ) {
    for (size_t index = scanner->context_count; index > 0; index -= 1) {
      const struct SourceContext *context = &scanner->contexts[index - 1];
      if (is_here_document_context(context->opener)) {
        return logical_fork(
          view,
          input,
          input->consumed,
          context->stage_count + 2,
          NULL,
          0
        );
      }
    }
  }
  struct SourceStage stages[4];
  here_document_body_stages(document, stages);
  return logical_fork(
    view,
    input,
    input->consumed,
    input->cursor.stage_count - 1,
    stages,
    3
  );
}

struct CommandStartScan {
  size_t word_length;
  bool has_content;
  bool has_second_character;
  bool in_word;
  bool awaiting_delimiter;
};

static bool command_start_feed(
  struct CommandStart *start,
  struct CommandStartScan *scan,
  int32_t current
) {
  if (scan->has_content && !scan->has_second_character) {
    start->second_character = current;
    scan->has_second_character = true;
  }
  if (!scan->has_content) {
    if (is_horizontal_blank(current)) {
      return true;
    }
    scan->has_content = true;
    start->first_character = current;
    scan->in_word = is_lowercase_letter(current);
    start->first_word_is_reserved_candidate = scan->in_word;
    scan->awaiting_delimiter = current == '}' || current == ';';
    if (scan->in_word) {
      start->first_word[scan->word_length++] = (char)current;
    }
    return scan->in_word || scan->awaiting_delimiter;
  }
  if (scan->in_word && is_lowercase_letter(current)) {
    if (scan->word_length < sizeof(start->first_word) - 1) {
      start->first_word[scan->word_length++] = (char)current;
    } else {
      start->first_word_is_reserved_candidate = false;
    }
    return true;
  }
  scan->in_word = false;
  scan->awaiting_delimiter = false;
  start->first_is_delimited = is_token_delimiter_character(current);
  return false;
}

static void command_start_finish(
  struct CommandStart *start,
  const struct CommandStartScan *scan
) {
  if (scan->in_word || scan->awaiting_delimiter) {
    start->first_is_delimited = true;
  }
}

static bool here_document_line_start(
  struct LogicalLexer *input,
  size_t end,
  struct CommandStart *start
) {
  *start = (struct CommandStart){0};
  struct LogicalLexer view;
  if (!logical_fork(
        &view,
        input,
        input->consumed,
        input->cursor.stage_count,
        NULL,
        0
      )) {
    return false;
  }
  struct CommandStartScan scan = {0};
  while (
    view.result == SOURCE_CHARACTER &&
    view.base + (size_t)view.character.origin.character < end &&
    view.lexer.lookahead != '\n' &&
    command_start_feed(start, &scan, view.lexer.lookahead)
  ) {
    view.lexer.advance(&view.lexer, false);
  }
  command_start_finish(start, &scan);
  bool valid = view.result != SOURCE_FAILURE;
  logical_clear(&view);
  return valid;
}

static enum HereDocumentLineKind read_here_document_line(
  const struct Scanner *scanner,
  TSLexer *lexer,
  const struct HereDocument *document,
  struct CommandStart *start
) {
  struct LogicalLexer *input = lookahead_input(lexer);
  if (input == NULL) {
    return HERE_DOCUMENT_LINE_INVALID;
  }
  if (start != NULL) {
    *start = (struct CommandStart){0};
  }
  struct LogicalLexer view;
  if (!here_document_source_view(&view, input, scanner, document)) {
    input->native->failed = true;
    return HERE_DOCUMENT_LINE_INVALID;
  }
  if (
    view.result == SOURCE_END ||
    view.lexer.lookahead == SOURCE_BACKQUOTE_BOUNDARY
  ) {
    logical_clear(&view);
    return HERE_DOCUMENT_LINE_END_OF_INPUT;
  }
  bool matches = match_here_document_line(&view, document);
  while (!lexer_at_input_end(&view.lexer)) {
    bool newline = view.lexer.lookahead == '\n';
    view.lexer.advance(&view.lexer, false);
    if (newline) break;
  }
  size_t end = view.consumed;
  bool valid = view.result != SOURCE_FAILURE &&
    (start == NULL || here_document_line_start(input, end, start));
  logical_clear(&view);
  if (
    !valid ||
    !lookahead_set_stages_at(lexer, end, input->cursor.stage_count, NULL, 0)
  ) {
    input->native->failed = true;
    return HERE_DOCUMENT_LINE_INVALID;
  }
  if (matches) {
    return HERE_DOCUMENT_LINE_DELIMITER;
  }
  if (
    start != NULL &&
    (start->first_character == 0 || start->first_character == '#')
  ) {
    return HERE_DOCUMENT_LINE_LAYOUT;
  }
  return HERE_DOCUMENT_LINE_CONTENT;
}

static bool scan_dollar_single_quote_token(TSLexer *lexer) {
  lexer->advance(lexer, false);
  if (!scan_dollar_single_quote_escape(lexer, NULL)) {
    return false;
  }
  lexer->mark_end(lexer);
  lexer->result_symbol = DOLLAR_SINGLE_QUOTE_ESCAPE;
  return true;
}

static bool scan_delimiter_single_quoted_segment(
  TSLexer *lexer,
  struct ByteBuffer *delimiter,
  bool dollar
) {
  bool disabled = lookahead_local_disabled(lexer);
  if (!lookahead_local_policy(lexer, true)) {
    return false;
  }
  bool terminated = false;
  while (!lexer_at_eof(lexer)) {
    int32_t character = lexer->lookahead;
    if (character == '\'') {
      lexer->advance(lexer, false);
      return lookahead_local_policy(lexer, disabled);
    }
    if (dollar && character == '\\') {
      lexer->advance(lexer, false);
      size_t start = delimiter == NULL ? 0 : delimiter->length;
      if (!scan_dollar_single_quote_escape(
            lexer,
            terminated ? NULL : delimiter
          )) {
        return false;
      }
      if (delimiter != NULL && !terminated) {
        for (size_t index = start; index < delimiter->length; index += 1) {
          if (delimiter->data[index] == 0) {
            delimiter->length = index;
            terminated = true;
            break;
          }
        }
      }
      continue;
    }
    if (!advance_source(lexer, terminated ? NULL : delimiter)) return false;
  }
  return false;
}

enum DelimiterReadResult {
  DELIMITER_READ_INVALID,
  DELIMITER_READ_RESOURCE_FAILURE,
  DELIMITER_READ_INCOMPLETE,
  DELIMITER_READ_WORD,
};

struct DelimiterReader {
  TSLexer *lexer;
  struct ByteBuffer delimiter;
  struct DelimiterGroupBuffer groups;
  enum DelimiterQuote quote;
  bool has_word_content;
  bool quoted;
  bool valid;
};

enum DelimiterStep {
  DELIMITER_STEP_NEXT,
  DELIMITER_STEP_END,
};

static struct DelimiterGroupFrame *
delimiter_top_group(struct DelimiterReader *reader) {
  return &reader->groups.data[reader->groups.length - 1];
}

static void pop_delimiter_group(struct DelimiterReader *reader) {
  struct DelimiterGroupBuffer *groups = &reader->groups;
  reader->quote = groups->data[groups->length - 1].parent_quote;
  groups->length -= 1;
}

static bool delimiter_close_nearest_group(
  struct DelimiterReader *reader,
  enum DelimiterGroupKind kind
) {
  size_t depth = reader->groups.length;
  while (
    depth > 0 &&
    reader->groups.data[depth - 1].kind == DELIMITER_GROUP_PARAMETER
  ) {
    depth -= 1;
    if (
      kind == DELIMITER_GROUP_COMMAND &&
      delimiter_quote_is_double(reader->groups.data[depth].parent_quote)
    ) {
      return false;
    }
  }
  if (depth == 0 || reader->groups.data[depth - 1].kind != kind) {
    return false;
  }
  reader->valid = advance_source(reader->lexer, &reader->delimiter);
  while (reader->groups.length >= depth) {
    pop_delimiter_group(reader);
  }
  return true;
}

static bool delimiter_open_backquote(struct DelimiterReader *reader) {
  if (!advance_source(reader->lexer, &reader->delimiter)) return false;
  if (!push_delimiter_group(
        &reader->groups,
        '`',
        DELIMITER_GROUP_BACKQUOTE,
        reader->quote
      )) {
    return false;
  }
  reader->quote = DELIMITER_UNQUOTED;
  return true;
}

static bool delimiter_consume_prefix(TSLexer *lexer, int32_t character) {
  lexer->advance(lexer, false);
  return character != '\\' || lookahead_restart_continuations(lexer);
}

static bool delimiter_parameter_operator(
  struct DelimiterReader *reader,
  int32_t character
) {
  TSLexer *lexer = reader->lexer;
  if (character == '#' || character == '%') {
    if (reader->quote == DELIMITER_PARAMETER_DOUBLE_QUOTED) {
      delimiter_top_group(reader)->keeps_backslash = false;
    }
    reader->quote = DELIMITER_UNQUOTED;
  } else if (character == ':') {
    if (!append_byte(&reader->delimiter, ':') || lexer_at_input_end(lexer)) {
      return false;
    }
    character = lexer->lookahead;
    if (!delimiter_consume_prefix(lexer, character)) {
      return false;
    }
  }
  return append_codepoint(&reader->delimiter, character);
}

static bool delimiter_parameter_prefix(struct DelimiterReader *reader) {
  TSLexer *lexer = reader->lexer;
  struct ByteBuffer *delimiter = &reader->delimiter;
  if (lexer_at_input_end(lexer)) return false;
  int32_t character = lexer->lookahead;
  if (character == '}') return true;
  if (character == '#') {
    if (!advance_source(lexer, delimiter) || lexer_at_input_end(lexer)) {
      return false;
    }
    character = lexer->lookahead;
    if (character == '}') return true;
    if (!delimiter_consume_prefix(lexer, character)) return false;
    if (character >= 0 && character <= 0x7f && lexer->lookahead == '}') {
      return !is_parameter_start_character(character) ||
        append_codepoint(delimiter, character);
    }
    return delimiter_parameter_operator(reader, character);
  }
  if (!is_parameter_start_character(character)) {
    uint8_t bytes[4];
    size_t length;
    return delimiter_consume_prefix(lexer, character) &&
      encode_utf8_scalar(character, bytes, &length) &&
      append_bytes(delimiter, bytes + 1, length - 1);
  }
  bool name = is_name_start_character(character);
  bool positional = is_decimal_digit(character);
  do {
    if (!advance_source(lexer, delimiter)) return false;
  } while (
    (name && is_name_character(lexer->lookahead)) ||
    (positional && is_decimal_digit(lexer->lookahead))
  );
  if (lexer_at_input_end(lexer)) return false;
  character = lexer->lookahead;
  if (character == '}') return true;
  return delimiter_consume_prefix(lexer, character) &&
    delimiter_parameter_operator(reader, character);
}

static bool push_dollar_delimiter_group(struct DelimiterReader *reader) {
  TSLexer *lexer = reader->lexer;
  enum DelimiterQuote parent_quote = reader->quote;
  int32_t opening = lexer->lookahead;
  char closing = opening == '(' ? ')' : '}';
  enum DelimiterGroupKind kind =
    opening == '(' ? DELIMITER_GROUP_COMMAND : DELIMITER_GROUP_PARAMETER;
  if (
    !push_delimiter_group(&reader->groups, closing, kind, parent_quote) ||
    !advance_source(lexer, &reader->delimiter)
  ) {
    return false;
  }
  reader->quote = opening == '{' && delimiter_quote_is_double(parent_quote)
    ? DELIMITER_PARAMETER_DOUBLE_QUOTED
    : DELIMITER_UNQUOTED;

  if (opening == '{') return delimiter_parameter_prefix(reader);

  if (opening == '(' && lexer->lookahead == '(') {
    delimiter_top_group(reader)->kind = DELIMITER_GROUP_ARITHMETIC;
    if (!advance_source(lexer, &reader->delimiter)) return false;
    reader->quote = DELIMITER_ARITHMETIC;
  }

  return true;
}

static bool delimiter_dollar_form(struct DelimiterReader *reader) {
  TSLexer *lexer = reader->lexer;
  if (!append_byte(&reader->delimiter, '$')) return false;
  if (lexer->lookahead == '(' || lexer->lookahead == '{') {
    return push_dollar_delimiter_group(reader);
  }
  return skip_dollar_parameter(lexer, &reader->delimiter);
}

static bool delimiter_in_parameter(struct DelimiterReader *reader) {
  size_t depth = reader->groups.length;
  while (
    depth > 0 &&
    reader->groups.data[depth - 1].kind == DELIMITER_GROUP_DOUBLE_QUOTE
  )
    depth -= 1;
  return depth > 0 &&
    reader->groups.data[depth - 1].kind == DELIMITER_GROUP_PARAMETER;
}

static bool delimiter_escape_follows(struct DelimiterReader *reader) {
  int32_t character = reader->lexer->lookahead;
  return is_double_quote_escape(character) ||
    (delimiter_in_parameter(reader) && character == '}');
}

static bool scan_delimiter_double_quoted_character(
  struct DelimiterReader *reader,
  bool *quoted
) {
  TSLexer *lexer = reader->lexer;
  struct ByteBuffer *delimiter = &reader->delimiter;
  *quoted = false;
  int32_t character = lexer->lookahead;
  if (lexer_at_eof(lexer)) {
    return false;
  }

  if (character == '"') {
    if (reader->quote == DELIMITER_PARAMETER_DOUBLE_QUOTED) {
      if (!push_delimiter_group(
            &reader->groups,
            '"',
            DELIMITER_GROUP_DOUBLE_QUOTE,
            reader->quote
          )) {
        return false;
      }
      reader->quote = DELIMITER_DOUBLE_QUOTED;
    } else if (
      reader->groups.length > 0 &&
      delimiter_top_group(reader)->kind == DELIMITER_GROUP_DOUBLE_QUOTE
    ) {
      *quoted = true;
      pop_delimiter_group(reader);
    } else {
      *quoted = true;
      reader->quote = DELIMITER_UNQUOTED;
    }
    lexer->advance(lexer, false);
    return true;
  }

  if (character == '$') {
    lexer->advance(lexer, false);
    return delimiter_dollar_form(reader);
  }

  if (character == '`') {
    return delimiter_open_backquote(reader);
  }

  if (character == '\\') {
    lexer->advance(lexer, false);
    *quoted = true;
    if (delimiter_escape_follows(reader)) {
      return advance_source(lexer, delimiter);
    }
    if (!append_byte(delimiter, '\\')) return false;
    if (reader->quote == DELIMITER_ARITHMETIC && !lexer_at_input_end(lexer)) {
      return advance_source(lexer, delimiter);
    }
    return true;
  }

  return advance_source(lexer, delimiter);
}

static bool delimiter_parameter_quote_step(
  struct DelimiterReader *reader,
  int32_t character
) {
  if (character != '}') {
    return false;
  }
  reader->valid = advance_source(reader->lexer, &reader->delimiter);
  pop_delimiter_group(reader);
  return true;
}

static void delimiter_single_quoted_step(struct DelimiterReader *reader) {
  reader->valid = scan_delimiter_single_quoted_segment(
    reader->lexer,
    &reader->delimiter,
    reader->quote == DELIMITER_DOLLAR_SINGLE_QUOTED
  );
  if (reader->valid) {
    reader->quote = DELIMITER_UNQUOTED;
  }
}

static void delimiter_double_quoted_step(struct DelimiterReader *reader) {
  bool quoted;
  reader->valid = scan_delimiter_double_quoted_character(reader, &quoted);
  if (quoted) {
    reader->quoted = true;
  }
}

static void delimiter_dollar(struct DelimiterReader *reader) {
  TSLexer *lexer = reader->lexer;
  reader->has_word_content = true;
  lexer->advance(lexer, false);

  if (lexer->lookahead == '\'') {
    reader->quoted = true;
    reader->quote = DELIMITER_DOLLAR_SINGLE_QUOTED;
    lexer->advance(lexer, false);
    return;
  }

  reader->valid = delimiter_dollar_form(reader);
}

static void delimiter_backslash(struct DelimiterReader *reader) {
  TSLexer *lexer = reader->lexer;
  lexer->advance(lexer, false);
  reader->has_word_content = true;
  if (lexer_at_input_end(lexer)) {
    reader->valid = append_byte(&reader->delimiter, '\\');
    return;
  }
  reader->quoted = true;
  bool kept = reader->groups.length > 0 &&
    delimiter_top_group(reader)->keeps_backslash &&
    !delimiter_escape_follows(reader);
  reader->valid = (!kept || append_byte(&reader->delimiter, '\\')) &&
    advance_source(lexer, &reader->delimiter);
}

static void delimiter_plain_character(struct DelimiterReader *reader) {
  reader->has_word_content = true;
  reader->valid = advance_source(reader->lexer, &reader->delimiter);
}

static bool
delimiter_structured_start(struct DelimiterReader *reader, int32_t character) {
  TSLexer *lexer = reader->lexer;
  if (
    (character == '\'' || character == '"') &&
    reader->quote != DELIMITER_ARITHMETIC
  ) {
    reader->has_word_content = true;
    if (character == '\'') reader->quoted = true;
    reader->quote =
      character == '\'' ? DELIMITER_SINGLE_QUOTED : DELIMITER_DOUBLE_QUOTED;
    lexer->advance(lexer, false);
    return true;
  }
  if (character == '\\') {
    delimiter_backslash(reader);
    return true;
  }
  if (character == '`') {
    reader->has_word_content = true;
    reader->valid = delimiter_open_backquote(reader);
    return true;
  }
  if (character == '$') {
    delimiter_dollar(reader);
    return true;
  }
  return false;
}

static enum DelimiterStep
delimiter_unquoted_step(struct DelimiterReader *reader, int32_t character) {
  TSLexer *lexer = reader->lexer;
  if (reader->groups.length == 0 && is_token_delimiter(lexer)) {
    return DELIMITER_STEP_END;
  }

  if (
    !reader->has_word_content && reader->groups.length == 0 && character == '#'
  ) {
    reader->valid = false;
    return DELIMITER_STEP_END;
  }

  if (delimiter_structured_start(reader, character)) {
    return DELIMITER_STEP_NEXT;
  }

  if (
    character == ')' &&
    delimiter_close_nearest_group(reader, DELIMITER_GROUP_COMMAND)
  ) {
    return DELIMITER_STEP_NEXT;
  }

  if (
    reader->groups.length > 0 &&
    character == delimiter_top_group(reader)->closing
  ) {
    if (delimiter_top_group(reader)->kind == DELIMITER_GROUP_ARITHMETIC) {
      reader->valid = advance_source(lexer, &reader->delimiter);
      if (lexer->lookahead != ')') return DELIMITER_STEP_NEXT;
    }
    reader->valid = advance_source(lexer, &reader->delimiter);
    pop_delimiter_group(reader);
    return DELIMITER_STEP_NEXT;
  }

  if (
    reader->groups.length > 0 &&
    reader->quote == DELIMITER_ARITHMETIC &&
    character == '('
  ) {
    if (!push_delimiter_group(
          &reader->groups,
          ')',
          DELIMITER_GROUP_ARITHMETIC_PAREN,
          reader->quote
        )) {
      reader->valid = false;
      return DELIMITER_STEP_NEXT;
    }
  }

  if (lexer_at_eof(lexer)) {
    return DELIMITER_STEP_END;
  }
  delimiter_plain_character(reader);
  return DELIMITER_STEP_NEXT;
}

static enum DelimiterStep delimiter_step(struct DelimiterReader *reader) {
  TSLexer *lexer = reader->lexer;
  int32_t character = lexer->lookahead;
  if (character == SOURCE_BACKQUOTE_BOUNDARY) {
    return DELIMITER_STEP_END;
  }
  if (
    character == '`' &&
    reader->quote != DELIMITER_SINGLE_QUOTED &&
    reader->quote != DELIMITER_DOLLAR_SINGLE_QUOTED &&
    delimiter_close_nearest_group(reader, DELIMITER_GROUP_BACKQUOTE)
  ) {
    return DELIMITER_STEP_NEXT;
  }
  if (
    reader->quote == DELIMITER_PARAMETER_DOUBLE_QUOTED &&
    delimiter_parameter_quote_step(reader, character)
  ) {
    return DELIMITER_STEP_NEXT;
  }
  if (
    reader->quote == DELIMITER_SINGLE_QUOTED ||
    reader->quote == DELIMITER_DOLLAR_SINGLE_QUOTED
  ) {
    delimiter_single_quoted_step(reader);
    return DELIMITER_STEP_NEXT;
  }
  if (
    reader->quote == DELIMITER_DOUBLE_QUOTED ||
    reader->quote == DELIMITER_PARAMETER_DOUBLE_QUOTED ||
    (reader->quote == DELIMITER_ARITHMETIC &&
      (character == '$' || character == '`' || character == '\\'))
  ) {
    delimiter_double_quoted_step(reader);
    return DELIMITER_STEP_NEXT;
  }
  return delimiter_unquoted_step(reader, character);
}

static enum DelimiterReadResult read_here_document_delimiter(
  TSLexer *lexer,
  const struct Scanner *scanner,
  bool strip_tabs,
  struct HereDocument *document
) {
  struct LogicalLexer *input = lookahead_input(lexer);
  struct DelimiterReader reader = {
    .lexer = lexer,
    .valid = true,
  };
  if (input == NULL) return DELIMITER_READ_RESOURCE_FAILURE;

  while (reader.valid && delimiter_step(&reader) == DELIMITER_STEP_NEXT) {
  }

  bool complete = reader.valid &&
    reader.has_word_content &&
    reader.quote == DELIMITER_UNQUOTED &&
    reader.groups.length == 0;
  ts_free(reader.groups.data);
  if (!complete) {
    ts_free(reader.delimiter.data);
    if (reader.delimiter.failed || reader.groups.failed) {
      return DELIMITER_READ_RESOURCE_FAILURE;
    }
    return lexer_at_eof(lexer) ? DELIMITER_READ_INCOMPLETE
                               : DELIMITER_READ_INVALID;
  }

  if (reader.delimiter.length > SCANNER_STATE_CAPACITY) {
    ts_free(reader.delimiter.data);
    return DELIMITER_READ_RESOURCE_FAILURE;
  }
  *document = (struct HereDocument){
    .delimiter = (uint8_t *)reader.delimiter.data,
    .delimiter_length = reader.delimiter.length,
    .quoted = reader.quoted,
    .strip_tabs = strip_tabs ||
      (scanner != NULL &&
        scanner->active_frame.count > 0 &&
        scanner->active_frame.documents[0].strip_tabs),
  };
  return DELIMITER_READ_WORD;
}

static bool scan_here_document_delimiter(
  struct Scanner *scanner,
  TSLexer *lexer,
  bool strip_tabs
) {
  lexer->mark_end(lexer);
  struct HereDocument document;
  enum DelimiterReadResult result =
    read_here_document_delimiter(lexer, scanner, strip_tabs, &document);
  if (result != DELIMITER_READ_WORD) {
    if (result == DELIMITER_READ_RESOURCE_FAILURE) {
      lookahead_fail((struct LookaheadLexer *)lexer);
    }
    return false;
  }
  if (
    lookahead_is_pending(lexer) || !append_pending_document(scanner, document)
  ) {
    clear_document(&document);
    if (!lookahead_is_pending(lexer)) {
      lookahead_fail((struct LookaheadLexer *)lexer);
    }
    return false;
  }
  lexer->mark_end(lexer);
  lexer->result_symbol = strip_tabs ? HERE_END_STRIP_BEGIN : HERE_END_BEGIN;
  return true;
}

static bool scan_delimited_character_token(TSLexer *lexer, enum Token symbol) {
  return accept_character(lexer, symbol) && is_token_delimiter(lexer);
}

static bool read_reserved_word(TSLexer *lexer, char *word) {
  unsigned length = 0;

  while (is_lowercase_letter(lexer->lookahead)) {
    if (length == 5) {
      return false;
    }
    word[length] = (char)lexer->lookahead;
    length += 1;
    lexer->advance(lexer, false);
  }

  word[length] = '\0';
  return length > 0 && is_token_delimiter(lexer);
}

static bool word_source_can_continue(const bool *valid_symbols) {
  return valid_symbols[LITERAL_BEGIN] ||
    valid_symbols[ASSIGNMENT_LITERAL_BEGIN] ||
    valid_symbols[PARAMETER_LITERAL_BEGIN] ||
    valid_symbols[WORD_FALLBACK_LITERAL_BEGIN] ||
    valid_symbols[ASSIGNMENT_FALLBACK_LITERAL_BEGIN] ||
    valid_symbols[PARAMETER_FALLBACK_LITERAL_BEGIN];
}

static bool scan_reserved_word(TSLexer *lexer, const bool *valid_symbols) {
  if (word_source_can_continue(valid_symbols)) {
    return false;
  }
  lexer->mark_end(lexer);
  char word[6];
  if (!read_reserved_word(lexer, word)) {
    return false;
  }
  const struct ReservedWord *reserved_word = find_reserved_word(word);
  if (reserved_word == NULL || !valid_symbols[reserved_word->symbol]) {
    return false;
  }
  lexer->mark_end(lexer);
  lexer->result_symbol = (TSSymbol)reserved_word->symbol;
  return true;
}

static bool scan_horizontal_blanks(TSLexer *lexer) {
  bool found = false;
  while (is_horizontal_blank(lexer->lookahead)) {
    found = true;
    lexer->advance(lexer, false);
  }
  return found;
}

static bool
scan_name_or_reserved_word(TSLexer *lexer, const bool *valid_symbols) {
  char word[9];
  size_t length = 0;
  bool candidate = true;

  lexer->mark_end(lexer);
  do {
    if (
      candidate &&
      is_lowercase_letter(lexer->lookahead) &&
      length < sizeof(word) - 1
    ) {
      word[length] = (char)lexer->lookahead;
      length += 1;
    } else {
      candidate = false;
    }
    lexer->advance(lexer, false);
  } while (is_name_character(lexer->lookahead));

  lexer->mark_end(lexer);

  word[candidate ? length : 0] = '\0';
  const struct ReservedWord *reserved_word = find_reserved_word(word);

  if (lexer->lookahead == '=') {
    if (!valid_symbols[ASSIGNMENT_NAME_TOKEN]) {
      return false;
    }
    lexer->result_symbol = ASSIGNMENT_NAME_TOKEN;
    return true;
  }

  if (!is_token_delimiter(lexer)) {
    return false;
  }

  if (valid_symbols[FNAME_TOKEN] && reserved_word == NULL) {
    scan_horizontal_blanks(lexer);
    if (lexer->lookahead == '(' && !is_special_builtin_name(word)) {
      lexer->result_symbol = FNAME_TOKEN;
      return true;
    }
  }

  if (
    reserved_word == NULL ||
    (!valid_symbols[reserved_word->symbol] && !valid_symbols[FNAME_TOKEN])
  ) {
    return false;
  }
  lexer->result_symbol = (TSSymbol)reserved_word->symbol;
  return true;
}

static bool scan_case_item_terminator(TSLexer *lexer) {
  lexer->advance(lexer, false);
  return lexer->lookahead == ';' || lexer->lookahead == '&';
}

static bool classify_scanned_comment_boundary(
  TSLexer *lexer,
  const bool *valid_symbols,
  bool comment_reaches_input_end
) {
  if (comment_reaches_input_end && valid_symbols[TRAILING_COMMENT_BOUNDARY]) {
    lexer->result_symbol = TRAILING_COMMENT_BOUNDARY;
    return true;
  }
  if (valid_symbols[COMMENT_BOUNDARY]) {
    lexer->result_symbol = COMMENT_BOUNDARY;
    return true;
  }
  return false;
}

static bool
classify_comment_boundary(TSLexer *lexer, const bool *valid_symbols) {
  if (
    !valid_symbols[COMMENT_BOUNDARY] &&
    !valid_symbols[TRAILING_COMMENT_BOUNDARY]
  ) {
    return false;
  }
  bool comment_reaches_input_end = false;
  if (valid_symbols[TRAILING_COMMENT_BOUNDARY]) {
    advance_to_comment_end(lexer);
    comment_reaches_input_end = lexer_at_input_end(lexer);
  }
  return classify_scanned_comment_boundary(
    lexer,
    valid_symbols,
    comment_reaches_input_end
  );
}

static bool
closing_reserved_word_ends_term(const char *word, const bool *valid_symbols) {
  const struct ReservedWord *reserved_word = find_reserved_word(word);
  if (reserved_word == NULL || !valid_symbols[reserved_word->symbol]) {
    return false;
  }
  switch (reserved_word->symbol) {
    case THEN_KEYWORD:
    case ELIF_KEYWORD:
    case ELSE_KEYWORD:
    case FI_KEYWORD:
    case DO_KEYWORD:
    case DONE_KEYWORD:
    case ESAC_KEYWORD:
      return true;
    default:
      return false;
  }
}

enum TermContinuation {
  TERM_SOURCE_CONTINUES,
  TERM_SOURCE_CLOSES,
  TERM_SOURCE_END,
  TERM_SOURCE_DEFER,
  TERM_SOURCE_FAILURE,
};

static enum TermContinuation classify_term_start(
  const struct CommandStart *start,
  const bool *valid_symbols
) {
  int32_t character = start->first_character;
  if (character == SOURCE_BACKQUOTE_BOUNDARY) {
    return TERM_SOURCE_END;
  }
  switch (character) {
    case ')':
      return valid_symbols[PUNCT_RIGHT_PARENTHESIS] ? TERM_SOURCE_CLOSES
                                                    : TERM_SOURCE_CONTINUES;
    case ';':
      return valid_symbols[CASE_ITEM_END] &&
          (start->second_character == ';' || start->second_character == '&')
        ? TERM_SOURCE_CLOSES
        : TERM_SOURCE_CONTINUES;
    case '}':
      return valid_symbols[RIGHT_BRACE] && start->first_is_delimited
        ? TERM_SOURCE_CLOSES
        : TERM_SOURCE_CONTINUES;
    default:
      break;
  }
  return start->first_word_is_reserved_candidate &&
      start->first_is_delimited &&
      closing_reserved_word_ends_term(start->first_word, valid_symbols)
    ? TERM_SOURCE_CLOSES
    : TERM_SOURCE_CONTINUES;
}

static enum TermContinuation probe_here_document_continuation(
  const struct Scanner *scanner,
  TSLexer *lexer,
  const bool *valid_symbols
) {
  const struct HereDocument *document = &scanner->active_frame.documents[0];
  while (true) {
    struct CommandStart start;
    enum HereDocumentLineKind kind =
      read_here_document_line(scanner, lexer, document, &start);
    switch (kind) {
      case HERE_DOCUMENT_LINE_LAYOUT:
        continue;
      case HERE_DOCUMENT_LINE_CONTENT:
        return classify_term_start(&start, valid_symbols);
      case HERE_DOCUMENT_LINE_DELIMITER:
        return TERM_SOURCE_DEFER;
      case HERE_DOCUMENT_LINE_END_OF_INPUT:
        return TERM_SOURCE_END;
      case HERE_DOCUMENT_LINE_INVALID:
        return TERM_SOURCE_FAILURE;
    }
  }
}

static bool
scan_command_continuation_operator(TSLexer *lexer, const bool *valid_symbols) {
  int32_t character = lexer->lookahead;
  lexer->advance(lexer, false);
  enum Token symbol = PIPE_CONTINUATION;
  if (lexer->lookahead == character) {
    lexer->advance(lexer, false);
    symbol = AND_OR_CONTINUATION;
  } else if (character == '&') {
    return false;
  }
  if (!valid_symbols[symbol]) {
    return false;
  }
  lexer->result_symbol = (TSSymbol)symbol;
  return true;
}

static bool scan_pipe_boundary(TSLexer *lexer, const bool *valid_symbols) {
  if (valid_symbols[PATTERN_CONTINUATION]) {
    lexer->result_symbol = PATTERN_CONTINUATION;
    return true;
  }
  return scan_command_continuation_operator(lexer, valid_symbols);
}

static bool is_word_element_start(const TSLexer *lexer) {
  int32_t character = lexer->lookahead;
  if (lexer_at_input_end(lexer)) {
    return false;
  }
  switch (character) {
    case '\n':
    case '#':
    case ';':
    case '&':
    case '|':
    case '(':
    case ')':
      return false;
    default:
      return true;
  }
}

static enum TermContinuation finish_term_continuation(
  const struct Scanner *scanner,
  TSLexer *lexer,
  const bool *valid_symbols
) {
  while (true) {
    scan_horizontal_blanks(lexer);
    if (lexer->lookahead == '#') {
      advance_to_comment_end(lexer);
      continue;
    }
    if (lexer->lookahead == '\n') {
      lexer->advance(lexer, false);
      if (scanner->active_frame.count > 0) {
        return probe_here_document_continuation(scanner, lexer, valid_symbols);
      }
      continue;
    }

    if (lookahead_has_failed(lexer)) {
      return TERM_SOURCE_FAILURE;
    }
    if (lexer_at_eof(lexer)) {
      return TERM_SOURCE_END;
    }
    struct CommandStart start = {0};
    struct CommandStartScan scan = {0};
    while (
      !lexer_at_eof(lexer) &&
      command_start_feed(&start, &scan, lexer->lookahead)
    ) {
      lexer->advance(lexer, false);
    }
    command_start_finish(&start, &scan);
    if (lookahead_has_failed(lexer)) {
      return TERM_SOURCE_FAILURE;
    }
    return classify_term_start(&start, valid_symbols);
  }
}

struct SeparatorTarget {
  bool redirect;
  bool assignment;
};

static bool scan_file_descriptor(TSLexer *lexer) {
  skip_decimal_digits(lexer);
  lexer->mark_end(lexer);
  if (lexer->lookahead != '<' && lexer->lookahead != '>') {
    return false;
  }

  lexer->result_symbol = FILE_DESCRIPTOR;
  return true;
}

static struct SeparatorTarget scan_separator_target(TSLexer *lexer) {
  struct SeparatorTarget target = {0};
  int32_t character = lexer->lookahead;
  if (character == '<' || character == '>') {
    target.redirect = true;
  } else if (is_decimal_digit(character)) {
    skip_decimal_digits(lexer);
    target.redirect = lexer->lookahead == '<' || lexer->lookahead == '>';
  } else if (is_name_start_character(character)) {
    skip_name(lexer);
    target.assignment = lexer->lookahead == '=';
  }
  return target;
}

static bool classify_word_separator(TSLexer *lexer, const bool *valid_symbols) {
  lexer->mark_end(lexer);
  struct SeparatorTarget target = scan_separator_target(lexer);

  if (target.assignment && valid_symbols[ASSIGNMENT_SEPARATOR_BEGIN]) {
    lexer->result_symbol = ASSIGNMENT_SEPARATOR_BEGIN;
    return true;
  }
  if (target.redirect && valid_symbols[REDIRECT_SEPARATOR_BEGIN]) {
    lexer->result_symbol = REDIRECT_SEPARATOR_BEGIN;
    return true;
  }
  if (valid_symbols[WORD_SEPARATOR_BEGIN]) {
    lexer->result_symbol = WORD_SEPARATOR_BEGIN;
    return true;
  }
  return false;
}

static bool classify_shell_boundary(
  TSLexer *lexer,
  const bool *valid_symbols,
  bool crossed_layout
) {
  int32_t character = lexer->lookahead;
  if (character == '|') {
    return scan_pipe_boundary(lexer, valid_symbols);
  }

  if (character == ')' && valid_symbols[PATTERN_END]) {
    lexer->result_symbol = PATTERN_END;
    return true;
  }

  if (character == ';' && valid_symbols[CASE_ITEM_END]) {
    if (!scan_case_item_terminator(lexer)) {
      return false;
    }
    lexer->result_symbol = CASE_ITEM_END;
    return true;
  }

  if (
    character == '#' &&
    (crossed_layout || !word_source_can_continue(valid_symbols)) &&
    classify_comment_boundary(lexer, valid_symbols)
  ) {
    return true;
  }

  if (
    valid_symbols[REDIRECT_LIST_BEGIN] &&
    (character == '<' || character == '>' || is_decimal_digit(character))
  ) {
    lexer->result_symbol = REDIRECT_LIST_BEGIN;
    return true;
  }

  return false;
}

static bool scan_layout_newline_boundary(
  const struct Scanner *scanner,
  TSLexer *lexer,
  const bool *valid_symbols
) {
  bool term_choice =
    valid_symbols[TERM_BOUNDARY] && valid_symbols[TERM_CONTINUATION];
  if (!term_choice) {
    lexer->mark_end(lexer);
  }
  enum TermContinuation continuation =
    finish_term_continuation(scanner, lexer, valid_symbols);
  if (
    continuation == TERM_SOURCE_DEFER || continuation == TERM_SOURCE_FAILURE
  ) {
    return false;
  }
  if (
    continuation == TERM_SOURCE_CONTINUES && valid_symbols[TERM_CONTINUATION]
  ) {
    lexer->result_symbol = TERM_CONTINUATION;
    return true;
  }
  if (
    continuation != TERM_SOURCE_CONTINUES &&
    valid_symbols[TERM_BOUNDARY] &&
    (term_choice || valid_symbols[PRE_NEWLINE_BLANK])
  ) {
    lexer->result_symbol = TERM_BOUNDARY;
    return true;
  }
  if (valid_symbols[PRE_NEWLINE_BLANK]) {
    lexer->result_symbol = PRE_NEWLINE_BLANK;
    return true;
  }
  return false;
}

static bool scan_separator_newline_boundary(
  const struct Scanner *scanner,
  TSLexer *lexer,
  const bool *valid_symbols
) {
  if (!valid_symbols[SEPARATOR_NEWLINE]) {
    return false;
  }
  lexer->mark_end(lexer);
  lexer->advance(lexer, false);
  int32_t following = lexer->lookahead;
  enum TermContinuation continuation =
    finish_term_continuation(scanner, lexer, valid_symbols);
  if (continuation == TERM_SOURCE_CONTINUES) {
    lexer->result_symbol = SEPARATOR_NEWLINE;
    return true;
  }
  if (
    (continuation == TERM_SOURCE_CLOSES || continuation == TERM_SOURCE_END) &&
    valid_symbols[TERM_BOUNDARY] &&
    (!lexer_at_eof(lexer) ||
      is_horizontal_blank(following) ||
      following == '\n' ||
      following == '#')
  ) {
    lexer->result_symbol = TERM_BOUNDARY;
    return true;
  }
  return false;
}

static bool scan_comment_term_boundary(
  const struct Scanner *scanner,
  TSLexer *lexer,
  const bool *valid_symbols
) {
  if (
    !valid_symbols[TERM_CONTINUATION] || has_startable_pending_document(scanner)
  ) {
    return classify_comment_boundary(lexer, valid_symbols);
  }
  advance_to_comment_end(lexer);
  bool reaches_end = lexer_at_input_end(lexer);
  if (!reaches_end) {
    enum TermContinuation continuation =
      finish_term_continuation(scanner, lexer, valid_symbols);
    if (continuation == TERM_SOURCE_FAILURE) {
      return false;
    }
    if (continuation == TERM_SOURCE_CONTINUES) {
      lexer->result_symbol = TERM_CONTINUATION;
      return true;
    }
    if (continuation != TERM_SOURCE_DEFER && valid_symbols[TERM_BOUNDARY]) {
      lexer->result_symbol = TERM_BOUNDARY;
      return true;
    }
  }
  return classify_scanned_comment_boundary(lexer, valid_symbols, reaches_end);
}

static bool scan_element_boundary(
  struct Scanner *scanner,
  TSLexer *lexer,
  const bool *valid_symbols
) {
  lexer->mark_end(lexer);
  bool crossed_layout = scan_horizontal_blanks(lexer);
  int32_t character = lexer->lookahead;
  if (character == '|') {
    return scan_pipe_boundary(lexer, valid_symbols);
  }
  if (character == '&') {
    return scan_command_continuation_operator(lexer, valid_symbols);
  }
  if (character == ';') {
    if (scan_case_item_terminator(lexer)) {
      lexer->result_symbol = CASE_ITEM_END;
      return valid_symbols[CASE_ITEM_END];
    }
    return false;
  }
  if (character == '\n') {
    if (has_startable_pending_document(scanner)) {
      return false;
    }
    return crossed_layout
      ? scan_layout_newline_boundary(scanner, lexer, valid_symbols)
      : scan_separator_newline_boundary(scanner, lexer, valid_symbols);
  }
  if (character == '#') {
    if (!crossed_layout && word_source_can_continue(valid_symbols)) {
      return false;
    }
    return scan_comment_term_boundary(scanner, lexer, valid_symbols);
  }
  if (
    crossed_layout &&
    (valid_symbols[WORD_SEPARATOR_BEGIN] ||
      valid_symbols[ASSIGNMENT_SEPARATOR_BEGIN] ||
      valid_symbols[REDIRECT_SEPARATOR_BEGIN]) &&
    is_word_element_start(lexer)
  ) {
    return classify_word_separator(lexer, valid_symbols);
  }
  return classify_shell_boundary(lexer, valid_symbols, crossed_layout);
}

static bool scan_shell_boundary(TSLexer *lexer, const bool *valid_symbols) {
  lexer->mark_end(lexer);
  bool crossed_layout = scan_horizontal_blanks(lexer);
  return classify_shell_boundary(lexer, valid_symbols, crossed_layout);
}

static bool classify_layout_run(TSLexer *lexer, const bool *valid_symbols) {
  int32_t character = lexer->lookahead;
  if (
    character == '#' &&
    (valid_symbols[COMMENT_BOUNDARY] ||
      valid_symbols[TRAILING_COMMENT_BOUNDARY])
  ) {
    return classify_comment_boundary(lexer, valid_symbols);
  }
  if (character == '\n' && valid_symbols[PRE_NEWLINE_BLANK]) {
    lexer->result_symbol = PRE_NEWLINE_BLANK;
    return true;
  }
  if (
    character == ';' &&
    valid_symbols[CASE_ITEM_END] &&
    scan_case_item_terminator(lexer)
  ) {
    lexer->result_symbol = CASE_ITEM_END;
    return true;
  }
  return false;
}

static enum ArithmeticOperatorCategory classify_arithmetic_operator(
  int32_t first,
  int32_t second,
  int32_t third,
  size_t *length
) {
  bool equals = second == '=';
  bool repeated = second == first;
  *length = 1;
  switch (first) {
    case '=':
      *length = equals ? 2 : 1;
      return equals ? ARITHMETIC_OPERATOR_CATEGORY_EQUALITY
                    : ARITHMETIC_OPERATOR_CATEGORY_ASSIGNMENT;
    case '!':
      *length = equals ? 2 : 1;
      return equals ? ARITHMETIC_OPERATOR_CATEGORY_EQUALITY
                    : ARITHMETIC_OPERATOR_CATEGORY_COUNT;
    case '|':
    case '&':
      *length = equals || repeated ? 2 : 1;
      if (equals) {
        return ARITHMETIC_OPERATOR_CATEGORY_ASSIGNMENT;
      }
      if (repeated) {
        return first == '|' ? ARITHMETIC_OPERATOR_CATEGORY_LOGICAL_OR
                            : ARITHMETIC_OPERATOR_CATEGORY_LOGICAL_AND;
      }
      return first == '|' ? ARITHMETIC_OPERATOR_CATEGORY_BITWISE_OR
                          : ARITHMETIC_OPERATOR_CATEGORY_BITWISE_AND;
    case '^':
    case '*':
    case '/':
    case '%':
      *length = equals ? 2 : 1;
      if (equals) {
        return ARITHMETIC_OPERATOR_CATEGORY_ASSIGNMENT;
      }
      return first == '^' ? ARITHMETIC_OPERATOR_CATEGORY_BITWISE_XOR
                          : ARITHMETIC_OPERATOR_CATEGORY_MULTIPLICATIVE;
    case '<':
    case '>':
      if (repeated) {
        *length = third == '=' ? 3 : 2;
        return third == '=' ? ARITHMETIC_OPERATOR_CATEGORY_ASSIGNMENT
                            : ARITHMETIC_OPERATOR_CATEGORY_SHIFT;
      }
      *length = equals ? 2 : 1;
      return ARITHMETIC_OPERATOR_CATEGORY_RELATIONAL;
    case '+':
    case '-':
      *length = equals || repeated ? 2 : 1;
      if (equals) {
        return ARITHMETIC_OPERATOR_CATEGORY_ASSIGNMENT;
      }
      return repeated ? ARITHMETIC_OPERATOR_CATEGORY_COUNT
                      : ARITHMETIC_OPERATOR_CATEGORY_ADDITIVE;
    case '?':
      return ARITHMETIC_OPERATOR_CATEGORY_QUESTION;
    case ':':
      return ARITHMETIC_OPERATOR_CATEGORY_COLON;
    default:
      return ARITHMETIC_OPERATOR_CATEGORY_COUNT;
  }
}

static bool arithmetic_operator_boundary_is_valid(const bool *valid_symbols) {
  for (
    size_t category = 0; category < ARITHMETIC_OPERATOR_CATEGORY_COUNT;
    category += 1
  ) {
    enum Token symbol = ARITHMETIC_OPERATOR_BOUNDARIES[category];
    if (valid_symbols[symbol]) {
      return true;
    }
  }
  return false;
}

static bool is_arithmetic_operator_start(int32_t character) {
  return is_one_of(character, "=!|&^<>+-*/%?:");
}

static bool
scan_arithmetic_boundary(TSLexer *lexer, const bool *valid_symbols) {
  lexer->mark_end(lexer);
  while (arithmetic_whitespace(lexer->lookahead)) {
    lexer->advance(lexer, false);
  }

  if (valid_symbols[ARITHMETIC_CLOSING_BOUNDARY] && lexer->lookahead == ')') {
    lexer->result_symbol = ARITHMETIC_CLOSING_BOUNDARY;
    return true;
  }

  int32_t first = lexer->lookahead;
  lexer->advance(lexer, false);
  int32_t second = lexer->lookahead;
  lexer->advance(lexer, false);
  size_t length;
  enum ArithmeticOperatorCategory category =
    classify_arithmetic_operator(first, second, lexer->lookahead, &length);
  if (category != ARITHMETIC_OPERATOR_CATEGORY_COUNT) {
    enum Token operator_symbol = ARITHMETIC_OPERATOR_BOUNDARIES[category];
    if (valid_symbols[operator_symbol]) {
      lexer->result_symbol = (TSSymbol)operator_symbol;
      return true;
    }
  }

  return false;
}

enum ValidationTokenKind {
  VALIDATION_TOKEN_NUMBER,
  VALIDATION_TOKEN_VARIABLE,
  VALIDATION_TOKEN_EXPANSION,
  VALIDATION_TOKEN_OPERATOR,
  VALIDATION_TOKEN_LEFT_PARENTHESIS,
  VALIDATION_TOKEN_RIGHT_PARENTHESIS,
};

enum {
  VALIDATION_OPERATOR_BANG = ARITHMETIC_OPERATOR_CATEGORY_COUNT,
  VALIDATION_OPERATOR_TILDE,
  VALIDATION_OPERATOR_REPEATED_SIGN,
};

static bool append_validation_token(
  struct ValidationTokenBuffer *tokens,
  uint8_t kind,
  uint8_t category
) {
  struct ValidationToken *data = source_grow(
    tokens->data,
    &tokens->capacity,
    tokens->length,
    sizeof(struct ValidationToken)
  );
  if (data == NULL) {
    return false;
  }
  tokens->data = data;
  tokens->data[tokens->length] =
    (struct ValidationToken){.kind = kind, .category = category};
  tokens->length += 1;
  return true;
}

static bool
append_arithmetic_source(struct ArithmeticScan *scan, int32_t character) {
  if (arithmetic_whitespace(character)) {
    character = ' ';
    if (
      scan->source_length > 0 && scan->source[scan->source_length - 1] == ' '
    ) {
      return true;
    }
  }
  if (character == -1 && scan->source_length > 0) {
    if (scan->source[scan->source_length - 1] == -1) {
      return true;
    }
    if (
      scan->source_length >= 4 &&
      scan->source[scan->source_length - 1] == ' ' &&
      scan->source[scan->source_length - 2] == -1 &&
      scan->source[scan->source_length - 3] == ' ' &&
      scan->source[scan->source_length - 4] == -1
    ) {
      scan->source_length -= 2;
    }
  }
  int32_t *source = source_grow(
    scan->source,
    &scan->source_capacity,
    scan->source_length,
    sizeof(int32_t)
  );
  if (source == NULL) {
    return false;
  }
  scan->source = source;
  scan->source[scan->source_length++] = character;
  return true;
}

static bool
advance_arithmetic_source(TSLexer *lexer, struct ArithmeticScan *scan) {
  if (!append_arithmetic_source(scan, lexer->lookahead)) {
    return false;
  }
  lexer->advance(lexer, false);
  return true;
}

static bool append_arithmetic_expansion(struct ArithmeticScan *scan) {
  scan->has_expansion = true;
  return append_arithmetic_source(scan, -1) &&
    append_validation_token(&scan->tokens, VALIDATION_TOKEN_EXPANSION, 0);
}

enum EmbeddedFrameKind {
  EMBEDDED_SOURCE,
  EMBEDDED_COMMAND_SUBSTITUTION,
  EMBEDDED_SUBSHELL,
  EMBEDDED_FUNCTION_HEADER,
};

struct EmbeddedFrame {
  char closer;
  enum EmbeddedFrameKind kind;
  struct CommandTracker command;
  bool double_quoted_parameter;
  enum ParameterQuoteState parameter_quote;
  struct LookaheadContext source_context;
};

struct EmbeddedSkip {
  struct EmbeddedFrame *frames;
  size_t frame_count;
  size_t frame_capacity;
  struct CaseTrackerBuffer cases;
  struct HereDocument *pending;
  size_t pending_count;
  bool started;
};

static void clear_embedded_skip(struct EmbeddedSkip *skip) {
  ts_free(skip->frames);
  ts_free(skip->cases.data);
  clear_document_array(&skip->pending, &skip->pending_count);
  *skip = (struct EmbeddedSkip){0};
}

static void clear_arithmetic_scan(struct ArithmeticScan *scan) {
  ts_free(scan->tokens.data);
  ts_free(scan->source);
  if (scan->embedded != NULL) {
    clear_embedded_skip(scan->embedded);
    ts_free(scan->embedded);
  }
  *scan = (struct ArithmeticScan){0};
}

static size_t embedded_substitution_depth(const struct EmbeddedSkip *skip) {
  size_t depth = skip->frame_count;
  while (
    depth > 0 && skip->frames[depth - 1].kind != EMBEDDED_COMMAND_SUBSTITUTION
  ) {
    depth -= 1;
  }
  return depth;
}

static void embedded_pop_frame(struct EmbeddedSkip *skip) {
  enum EmbeddedFrameKind kind = skip->frames[skip->frame_count - 1].kind;
  pop_case_trackers_at_depth(&skip->cases, skip->frame_count);
  skip->frame_count -= 1;
  if (kind == EMBEDDED_COMMAND_SUBSTITUTION) {
    discard_documents_above(
      &skip->pending,
      &skip->pending_count,
      skip->frame_count
    );
  }
}

static bool embedded_push_frame(
  struct EmbeddedSkip *skip,
  char closer,
  enum EmbeddedFrameKind kind,
  bool double_quoted
) {
  struct EmbeddedFrame *frames = source_grow(
    skip->frames,
    &skip->frame_capacity,
    skip->frame_count,
    sizeof(struct EmbeddedFrame)
  );
  if (frames == NULL) {
    return false;
  }
  skip->frames = frames;
  skip->frames[skip->frame_count] = (struct EmbeddedFrame){
    .closer = closer,
    .kind = kind,
    .double_quoted_parameter = closer == '}' && double_quoted,
  };
  reset_command_position(
    &skip->frames[skip->frame_count].command,
    COMMAND_POSITION_START
  );
  skip->frame_count += 1;
  return true;
}

static bool embedded_push_source(
  struct EmbeddedSkip *skip,
  TSLexer *lexer,
  char closer,
  bool double_quoted
) {
  enum EmbeddedFrameKind kind = closer == ')' || closer == '`'
    ? EMBEDDED_COMMAND_SUBSTITUTION
    : EMBEDDED_SOURCE;
  if (!embedded_push_frame(skip, closer, kind, double_quoted)) {
    return false;
  }
  return closer != '`' ||
    lookahead_backquote_begin(
      lexer,
      double_quoted,
      &skip->frames[skip->frame_count - 1].source_context
    );
}

static void embedded_note_word(struct EmbeddedSkip *skip, bool in_command) {
  if (!in_command) {
    return;
  }
  track_command_word_character(
    &skip->frames[skip->frame_count - 1].command.word,
    '\\'
  );
}

static enum ArithmeticValidation embedded_push_dollar_group(
  const struct Scanner *scanner,
  struct EmbeddedSkip *skip,
  TSLexer *lexer,
  bool double_quoted
) {
  bool command_context = lexer->lookahead == '(';
  lexer->advance(lexer, false);
  if (command_context && lexer->lookahead == '(') {
    return skip_ambiguous_substitution(scanner, lexer);
  }
  return embedded_push_source(
           skip,
           lexer,
           command_context ? ')' : '}',
           double_quoted
         )
    ? ARITHMETIC_VALIDATION_VALID
    : ARITHMETIC_VALIDATION_RESOURCE_FAILURE;
}

static enum ArithmeticValidation read_embedded_here_document_delimiter(
  const struct Scanner *scanner,
  TSLexer *lexer,
  bool strip_tabs,
  struct HereDocument *document
) {
  scan_horizontal_blanks(lexer);
  enum DelimiterReadResult result =
    read_here_document_delimiter(lexer, scanner, strip_tabs, document);
  if (result == DELIMITER_READ_WORD) {
    return ARITHMETIC_VALIDATION_VALID;
  }
  if (result == DELIMITER_READ_RESOURCE_FAILURE) {
    return ARITHMETIC_VALIDATION_RESOURCE_FAILURE;
  }
  return result == DELIMITER_READ_INCOMPLETE ? ARITHMETIC_VALIDATION_INCOMPLETE
                                             : ARITHMETIC_VALIDATION_INVALID;
}

static enum ArithmeticValidation skip_embedded_here_document_bodies(
  const struct Scanner *scanner,
  TSLexer *lexer,
  struct EmbeddedSkip *skip
) {
  const struct Scanner unquoted_scanner = {0};
  if (scanner == NULL) {
    scanner = &unquoted_scanner;
  }
  size_t depth = embedded_substitution_depth(skip);
  size_t retained = 0;
  enum HereDocumentLineKind kind = HERE_DOCUMENT_LINE_CONTENT;
  for (size_t index = 0; index < skip->pending_count; index += 1) {
    struct HereDocument *document = &skip->pending[index];
    if (document->declaration_depth < depth) {
      skip->pending[retained] = *document;
      retained += 1;
      continue;
    }
    while (
      kind != HERE_DOCUMENT_LINE_END_OF_INPUT &&
      kind != HERE_DOCUMENT_LINE_INVALID
    ) {
      kind = read_here_document_line(scanner, lexer, document, NULL);
      if (kind == HERE_DOCUMENT_LINE_DELIMITER) {
        break;
      }
    }
    clear_document(document);
  }
  skip->pending_count = retained;
  return kind == HERE_DOCUMENT_LINE_INVALID
    ? ARITHMETIC_VALIDATION_RESOURCE_FAILURE
    : ARITHMETIC_VALIDATION_VALID;
}

struct EmbeddedWalk {
  const struct Scanner *scanner;
  TSLexer *lexer;
  struct EmbeddedSkip *skip;
  enum ArithmeticValidation result;
};

static void embedded_backquote_boundary(
  struct EmbeddedWalk *walk,
  struct EmbeddedFrame *frame
) {
  TSLexer *lexer = walk->lexer;
  if (frame->closer != '`' || !logical_backquote_end(lookahead_input(lexer))) {
    walk->result = ARITHMETIC_VALIDATION_INCOMPLETE;
    return;
  }
  lexer->advance(lexer, false);
  if (!lookahead_context_end(lexer, &frame->source_context)) {
    walk->result = ARITHMETIC_VALIDATION_RESOURCE_FAILURE;
    return;
  }
  embedded_pop_frame(walk->skip);
}

static void embedded_quoted_step(
  struct EmbeddedWalk *walk,
  struct EmbeddedFrame *frame,
  int32_t character
) {
  TSLexer *lexer = walk->lexer;
  if (character == '\\') {
    skip_escape_run(lexer);
    return;
  }
  if (character == frame->closer) {
    lexer->advance(lexer, false);
    embedded_pop_frame(walk->skip);
    return;
  }
  if (character == '`' || character == '"') {
    lexer->advance(lexer, false);
    if (!embedded_push_source(walk->skip, lexer, (char)character, true)) {
      walk->result = ARITHMETIC_VALIDATION_RESOURCE_FAILURE;
    }
    return;
  }
  if (character == '$') {
    lexer->advance(lexer, false);
    if (lexer->lookahead == '(' || lexer->lookahead == '{') {
      walk->result =
        embedded_push_dollar_group(walk->scanner, walk->skip, lexer, true);
    } else {
      skip_dollar_parameter(lexer, NULL);
    }
    return;
  }
  lexer->advance(lexer, false);
}

static void embedded_dollar(struct EmbeddedWalk *walk, bool in_command) {
  TSLexer *lexer = walk->lexer;
  lexer->advance(lexer, false);
  embedded_note_word(walk->skip, in_command);
  if (lexer->lookahead == '(' || lexer->lookahead == '{') {
    walk->result =
      embedded_push_dollar_group(walk->scanner, walk->skip, lexer, false);
    return;
  }
  if (lexer->lookahead == '\'') {
    lexer->advance(lexer, false);
    if (!scan_delimiter_single_quoted_segment(lexer, NULL, true)) {
      walk->result = ARITHMETIC_VALIDATION_INCOMPLETE;
    }
    return;
  }
  skip_dollar_parameter(lexer, NULL);
}

static void embedded_redirect(
  struct EmbeddedWalk *walk,
  struct EmbeddedFrame *frame,
  int32_t character
) {
  TSLexer *lexer = walk->lexer;
  struct EmbeddedSkip *skip = walk->skip;
  begin_command_redirect(&frame->command);
  lexer->advance(lexer, false);
  if (character != '<' || lexer->lookahead != '<') {
    if (is_redirect_operator_suffix(character, lexer->lookahead)) {
      lexer->advance(lexer, false);
    }
    return;
  }
  lexer->advance(lexer, false);
  bool strip_tabs = lexer->lookahead == '-';
  if (strip_tabs) {
    lexer->advance(lexer, false);
  }
  struct HereDocument document;
  walk->result = read_embedded_here_document_delimiter(
    walk->scanner,
    lexer,
    strip_tabs,
    &document
  );
  if (walk->result != ARITHMETIC_VALIDATION_VALID) {
    return;
  }
  document.declaration_depth = embedded_substitution_depth(skip);
  if (!append_document(&skip->pending, &skip->pending_count, document)) {
    clear_document(&document);
    walk->result = ARITHMETIC_VALIDATION_RESOURCE_FAILURE;
    return;
  }
  frame->command.redirect_operand = false;
}

static void embedded_open_parenthesis(
  struct EmbeddedWalk *walk,
  struct EmbeddedFrame *frame,
  struct CaseTracker *active_case
) {
  walk->lexer->advance(walk->lexer, false);
  if (active_case != NULL && case_tracker_in_pattern(active_case->state)) {
    active_case->state = CASE_TRACKER_IN_PATTERN;
    reset_command_position(&frame->command, COMMAND_POSITION_START);
    return;
  }
  enum EmbeddedFrameKind kind =
    frame->command.function_name ? EMBEDDED_FUNCTION_HEADER : EMBEDDED_SUBSHELL;
  if (!embedded_push_frame(walk->skip, ')', kind, false)) {
    walk->result = ARITHMETIC_VALIDATION_RESOURCE_FAILURE;
  }
}

static void embedded_close_parenthesis(
  struct EmbeddedWalk *walk,
  struct EmbeddedFrame *frame,
  struct CaseTracker *active_case
) {
  struct EmbeddedSkip *skip = walk->skip;
  walk->lexer->advance(walk->lexer, false);
  if (active_case != NULL) {
    if (case_tracker_in_pattern(active_case->state)) {
      active_case->state = CASE_TRACKER_BODY;
      reset_command_position(&frame->command, COMMAND_POSITION_START);
    }
    return;
  }
  enum EmbeddedFrameKind kind = frame->kind;
  embedded_pop_frame(skip);
  if (
    skip->frame_count > 0 &&
    (kind == EMBEDDED_FUNCTION_HEADER || kind == EMBEDDED_SUBSHELL)
  ) {
    reset_command_position(
      &skip->frames[skip->frame_count - 1].command,
      kind == EMBEDDED_FUNCTION_HEADER ? COMMAND_POSITION_START
                                       : COMMAND_POSITION_CLOSED
    );
  }
}

static void embedded_plain_character(
  struct EmbeddedWalk *walk,
  struct EmbeddedFrame *frame,
  bool in_command,
  int32_t character
) {
  walk->lexer->advance(walk->lexer, false);
  if (!in_command || is_horizontal_blank(character)) {
    return;
  }
  if (
    character == '\n' ||
    character == ';' ||
    character == '&' ||
    character == '|'
  ) {
    enum CommandPosition position =
      character == '\n' && frame->command.position == COMMAND_POSITION_FOR_IN
      ? COMMAND_POSITION_FOR_IN
      : COMMAND_POSITION_START;
    reset_command_position(&frame->command, position);
  } else {
    track_command_word_character(&frame->command.word, character);
  }
}

static void embedded_step(
  struct EmbeddedWalk *walk,
  struct EmbeddedFrame *frame,
  bool in_command,
  struct CaseTracker *active_case,
  int32_t character
) {
  TSLexer *lexer = walk->lexer;
  struct EmbeddedSkip *skip = walk->skip;
  if (frame->closer == '}') {
    frame->parameter_quote =
      parameter_quote_state_after(frame->parameter_quote, character);
  }
  bool quoted_parameter = frame->double_quoted_parameter &&
    frame->parameter_quote != PARAMETER_QUOTE_PATTERN;

  if (character == SOURCE_BACKQUOTE_BOUNDARY) {
    embedded_backquote_boundary(walk, frame);
    return;
  }
  if (frame->closer == '"' || quoted_parameter) {
    embedded_quoted_step(walk, frame, character);
    return;
  }
  if (character == '\\') {
    if (!skip_escape_run(lexer)) {
      embedded_note_word(skip, in_command);
    }
    return;
  }
  if (character == '\'') {
    lexer->advance(lexer, false);
    if (!scan_delimiter_single_quoted_segment(lexer, NULL, false)) {
      walk->result = ARITHMETIC_VALIDATION_INCOMPLETE;
      return;
    }
    embedded_note_word(skip, in_command);
    return;
  }
  if (character == '"' || character == '`') {
    lexer->advance(lexer, false);
    embedded_note_word(skip, in_command);
    if (!embedded_push_source(skip, lexer, (char)character, false)) {
      walk->result = ARITHMETIC_VALIDATION_RESOURCE_FAILURE;
    }
    return;
  }
  if (character == '$') {
    embedded_dollar(walk, in_command);
    return;
  }
  if (character == '#' && in_command && !frame->command.word.active) {
    if (!advance_to_comment_end(lexer)) {
      walk->result = ARITHMETIC_VALIDATION_RESOURCE_FAILURE;
    }
    return;
  }
  if (
    in_command &&
    (character == '<' || character == '>') &&
    (active_case == NULL || active_case->state == CASE_TRACKER_BODY)
  ) {
    embedded_redirect(walk, frame, character);
    return;
  }
  if (character == '\n' && in_command && skip->pending_count > 0) {
    lexer->advance(lexer, false);
    walk->result =
      skip_embedded_here_document_bodies(walk->scanner, lexer, skip);
    reset_command_position(&frame->command, COMMAND_POSITION_START);
    return;
  }
  if (character == '(' && in_command) {
    embedded_open_parenthesis(walk, frame, active_case);
    return;
  }
  if (character == ')' && in_command) {
    embedded_close_parenthesis(walk, frame, active_case);
    return;
  }
  if (character == '}' && frame->closer == '}') {
    lexer->advance(lexer, false);
    embedded_pop_frame(skip);
    return;
  }
  if (
    in_command &&
    active_case != NULL &&
    active_case->state == CASE_TRACKER_BODY &&
    character == ';'
  ) {
    lexer->advance(lexer, false);
    if (lexer->lookahead == ';' || lexer->lookahead == '&') {
      lexer->advance(lexer, false);
      active_case->state = CASE_TRACKER_EXPECT_PATTERN;
    }
    reset_command_position(&frame->command, COMMAND_POSITION_START);
    return;
  }
  embedded_plain_character(walk, frame, in_command, character);
}

static enum ArithmeticValidation resume_embedded_construct(
  const struct Scanner *scanner,
  TSLexer *lexer,
  char initial_closer,
  bool double_quoted,
  struct EmbeddedSkip *skip
) {
  struct EmbeddedWalk walk = {
    .scanner = scanner,
    .lexer = lexer,
    .skip = skip,
    .result = ARITHMETIC_VALIDATION_VALID,
  };
  struct LookaheadLexer *lookahead = (struct LookaheadLexer *)lexer;
  size_t resume = lookahead->position;
  struct EmbeddedFrame previous_frame = {0};

  if (!skip->started) {
    if (!embedded_push_source(skip, lexer, initial_closer, double_quoted)) {
      lookahead_fail(lookahead);
      return ARITHMETIC_VALIDATION_RESOURCE_FAILURE;
    }
    skip->started = true;
  }

  while (walk.result == ARITHMETIC_VALIDATION_VALID && skip->frame_count > 0) {
    if (lexer_at_eof(lexer)) {
      walk.result = ARITHMETIC_VALIDATION_INCOMPLETE;
      break;
    }

    struct EmbeddedFrame *frame = &skip->frames[skip->frame_count - 1];
    bool in_command = frame->kind != EMBEDDED_SOURCE;
    int32_t character = lexer->lookahead;
    resume = lookahead->position;
    previous_frame = *frame;

    if (
      in_command &&
      is_token_delimiter(lexer) &&
      !finish_command_word(
        &skip->cases,
        skip->frame_count,
        &frame->command,
        character == '<' || character == '>'
      )
    ) {
      walk.result = ARITHMETIC_VALIDATION_RESOURCE_FAILURE;
      break;
    }
    struct CaseTracker *active_case =
      in_command ? active_case_tracker(&skip->cases, skip->frame_count) : NULL;
    embedded_step(&walk, frame, in_command, active_case, character);
  }

  if (!lookahead->failed && lookahead->requested != SIZE_MAX) {
    lookahead_seek(lookahead, resume);
    skip->frames[skip->frame_count - 1] = previous_frame;
  }
  if (walk.result == ARITHMETIC_VALIDATION_RESOURCE_FAILURE) {
    lookahead_fail(lookahead);
  }
  return walk.result;
}

static enum ArithmeticValidation skip_embedded_construct(
  const struct Scanner *scanner,
  TSLexer *lexer,
  char initial_closer,
  bool double_quoted
) {
  if (initial_closer == ')' && lexer->lookahead == '(') {
    return skip_ambiguous_substitution(scanner, lexer);
  }
  struct EmbeddedSkip skip = {0};
  enum ArithmeticValidation result = resume_embedded_construct(
    scanner,
    lexer,
    initial_closer,
    double_quoted,
    &skip
  );
  clear_embedded_skip(&skip);
  return result;
}

static bool skip_parameter_reference(TSLexer *lexer) {
  int32_t introducer = lexer->lookahead;
  if (is_name_start_character(introducer)) {
    skip_name(lexer);
    return true;
  }
  if (
    is_decimal_digit(introducer) || is_special_parameter_character(introducer)
  ) {
    lexer->advance(lexer, false);
    return true;
  }
  return false;
}

static bool skip_dollar_group(
  const struct Scanner *scanner,
  TSLexer *lexer,
  bool double_quoted
) {
  char closer = lexer->lookahead == '(' ? ')' : '}';
  lexer->advance(lexer, false);
  return skip_embedded_construct(
           scanner,
           lexer,
           closer,
           double_quoted && closer == '}'
         ) == ARITHMETIC_VALIDATION_VALID;
}

static bool scan_quoted_word_part(
  const struct Scanner *scanner,
  TSLexer *lexer,
  struct ByteBuffer *text,
  bool *dynamic
) {
  int32_t quote = lexer->lookahead;
  lexer->advance(lexer, false);
  if (quote == '\'') {
    return scan_delimiter_single_quoted_segment(lexer, text, false);
  }
  if (quote == '$') {
    if (lexer->lookahead == '\'') {
      lexer->advance(lexer, false);
      return scan_delimiter_single_quoted_segment(lexer, text, true);
    }
    *dynamic = true;
    if (lexer->lookahead == '(' || lexer->lookahead == '{') {
      return skip_dollar_group(scanner, lexer, false);
    }
    skip_parameter_reference(lexer);
    return true;
  }
  if (quote == '`') {
    *dynamic = true;
    return skip_embedded_construct(scanner, lexer, '`', false) ==
      ARITHMETIC_VALIDATION_VALID;
  }
  if (quote == '\\') {
    if (lexer_at_input_end(lexer)) {
      return false;
    }
    return advance_source(lexer, text);
  }
  while (!lexer_at_input_end(lexer)) {
    int32_t character = lexer->lookahead;
    if (character == '"') {
      lexer->advance(lexer, false);
      return true;
    }
    if (character == '`') {
      *dynamic = true;
      lexer->advance(lexer, false);
      if (
        skip_embedded_construct(scanner, lexer, '`', true) !=
        ARITHMETIC_VALIDATION_VALID
      )
        return false;
    } else if (character == '$') {
      lexer->advance(lexer, false);
      if (lexer->lookahead == '(' || lexer->lookahead == '{') {
        *dynamic = true;
        if (!skip_dollar_group(scanner, lexer, true)) return false;
      } else if (is_parameter_start_character(lexer->lookahead)) {
        *dynamic = true;
        skip_parameter_reference(lexer);
      } else if (!append_codepoint(text, '$')) return false;
    } else if (character == '\\') {
      lexer->advance(lexer, false);
      if (
        !is_double_quote_escape(lexer->lookahead) &&
        !append_codepoint(text, '\\')
      )
        return false;
      if (!advance_source(lexer, text)) return false;
    } else if (!advance_source(lexer, text)) {
      return false;
    }
  }
  return false;
}

static bool scan_declaration_word(
  const struct Scanner *scanner,
  TSLexer *lexer,
  const bool *valid
) {
  lexer->mark_end(lexer);
  struct ByteBuffer name = {0};
  bool dynamic = false;
  bool complete = true;
  while (!is_token_delimiter(lexer)) {
    if (
      is_quote_or_expansion_start(lexer->lookahead) || lexer->lookahead == '\\'
    ) {
      complete = scan_quoted_word_part(scanner, lexer, &name, &dynamic);
    } else {
      complete = advance_source(lexer, &name);
    }
    if (!complete || dynamic || name.length > 8) break;
  }
  enum Token symbol = TOKEN_COUNT;
  if (complete && !dynamic && is_token_delimiter(lexer)) {
    if (
      (name.length == 6 && memcmp(name.data, "export", 6) == 0) ||
      (name.length == 8 && memcmp(name.data, "readonly", 8) == 0)
    ) {
      symbol = DECLARATION_WORD_START;
    } else if (name.length == 7 && memcmp(name.data, "command", 7) == 0) {
      scan_horizontal_blanks(lexer);
      if (!valid[FNAME_TOKEN] || lexer->lookahead != '(') {
        symbol = FORWARDING_WORD_START;
      }
    }
  }
  ts_free(name.data);
  if (symbol == TOKEN_COUNT || !valid[symbol]) return false;
  lexer->result_symbol = (TSSymbol)symbol;
  return true;
}

enum BracketAtom {
  BRACKET_ATOM_PLAIN,
  BRACKET_ATOM_EMPTY,
  BRACKET_ATOM_MEMBER,
  BRACKET_ATOM_END,
};

static enum BracketAtom skip_bracket_quoted_atom(
  const struct Scanner *scanner,
  TSLexer *lexer,
  bool filename
) {
  if (
    !is_quote_or_expansion_start(lexer->lookahead) && lexer->lookahead != '\\'
  ) {
    return BRACKET_ATOM_PLAIN;
  }
  bool plain_quote = lexer->lookahead == '\'' || lexer->lookahead == '"';
  struct ByteBuffer text = {0};
  bool dynamic = false;
  bool accepted = scan_quoted_word_part(scanner, lexer, &text, &dynamic);
  bool slash =
    filename && text.length > 0 && memchr(text.data, '/', text.length) != NULL;
  bool empty = plain_quote && text.length == 0 && !dynamic;
  ts_free(text.data);
  return !accepted || slash ? BRACKET_ATOM_END
    : empty                 ? BRACKET_ATOM_EMPTY
                            : BRACKET_ATOM_MEMBER;
}

static bool
scan_plain_tilde_prefix(TSLexer *lexer, bool assignment, bool parameter) {
  lexer->advance(lexer, false);
  while (
    !pattern_boundary(lexer, parameter) &&
    lexer->lookahead != '/' &&
    !(assignment && lexer->lookahead == ':')
  ) {
    int32_t character = lexer->lookahead;
    if (is_one_of(character, "'\"`")) return false;
    lexer->advance(lexer, false);
    if (character == '\\' && !lexer_at_input_end(lexer)) return false;
    if (
      character == '$' &&
      (is_parameter_start_character(lexer->lookahead) ||
        is_one_of(lexer->lookahead, "({'"))
    )
      return false;
  }
  return true;
}

static bool assignment_tilde_follows(
  TSLexer *lexer,
  enum PatternMode mode,
  int32_t previous
) {
  if (
    mode != PATTERN_ASSIGNMENT || previous != ':' || lexer->lookahead != '~'
  ) {
    return false;
  }
  struct LookaheadLexer *lookahead = (struct LookaheadLexer *)lexer;
  size_t position = lookahead->position;
  bool plain = scan_plain_tilde_prefix(lexer, true, false);
  lookahead_seek(lookahead, position);
  return plain;
}

static bool
is_bracket_literal_boundary(const TSLexer *lexer, enum PatternMode mode) {
  return pattern_boundary(
           lexer,
           mode == PATTERN_PARAMETER || mode == PATTERN_PARAMETER_TILDE
         ) ||
    (mode == PATTERN_ASSIGNMENT_TILDE && lexer->lookahead == ':') ||
    ((mode == PATTERN_WORD_TILDE ||
       mode == PATTERN_ASSIGNMENT_TILDE ||
       mode == PATTERN_PARAMETER_TILDE) &&
      lexer->lookahead == '/');
}

enum BracketInput {
  BRACKET_INPUT_COLON,
  BRACKET_INPUT_DOT,
  BRACKET_INPUT_EQUALS,
  BRACKET_INPUT_OPEN,
  BRACKET_INPUT_CLOSE,
  BRACKET_INPUT_NEGATION,
  BRACKET_INPUT_HYPHEN,
  BRACKET_INPUT_MEMBER,
};

enum BracketClassStage {
  BRACKET_CLASS_EMPTY,
  BRACKET_CLASS_FILLED,
  BRACKET_CLASS_MARKED,
  BRACKET_CLASS_STAGE_COUNT,
};

enum BracketPhase {
  BRACKET_PHASE_NEGATION,
  BRACKET_PHASE_FIRST,
  BRACKET_PHASE_MEMBERS,
  BRACKET_PHASE_OPENED,
  BRACKET_PHASE_ENDPOINT,
  BRACKET_PHASE_RANGE_END,
  BRACKET_PHASE_RANGE_OPENED,
  BRACKET_PHASE_CLASS,
  BRACKET_PHASE_RANGE_SYMBOL = BRACKET_PHASE_CLASS +
    (BRACKET_INPUT_EQUALS + 1) * BRACKET_CLASS_STAGE_COUNT,
  BRACKET_PHASE_COUNT = BRACKET_PHASE_RANGE_SYMBOL + BRACKET_CLASS_STAGE_COUNT,
  BRACKET_PHASE_INCOMPLETE = BRACKET_PHASE_COUNT,
  BRACKET_PHASE_COMPLETE,
};

enum { BRACKET_CHAINS_LIMIT = 1 << BRACKET_PHASE_COUNT };

static enum BracketInput bracket_input(int32_t character) {
  switch (character) {
    case ':':
      return BRACKET_INPUT_COLON;
    case '.':
      return BRACKET_INPUT_DOT;
    case '=':
      return BRACKET_INPUT_EQUALS;
    case '[':
      return BRACKET_INPUT_OPEN;
    case ']':
      return BRACKET_INPUT_CLOSE;
    case '!':
    case '^':
      return BRACKET_INPUT_NEGATION;
    case '-':
      return BRACKET_INPUT_HYPHEN;
    default:
      return BRACKET_INPUT_MEMBER;
  }
}

static unsigned bracket_phase_after(unsigned phase, enum BracketInput input) {
  if (phase >= BRACKET_PHASE_CLASS) {
    bool range_end = phase >= BRACKET_PHASE_RANGE_SYMBOL;
    unsigned base =
      range_end ? BRACKET_PHASE_RANGE_SYMBOL : BRACKET_PHASE_CLASS;
    unsigned marker = range_end ? BRACKET_INPUT_DOT
                                : (phase - base) / BRACKET_CLASS_STAGE_COUNT;
    unsigned stage = (phase - base) % BRACKET_CLASS_STAGE_COUNT;
    if (input == BRACKET_INPUT_CLOSE) {
      if (stage == BRACKET_CLASS_MARKED) {
        return !range_end && marker == BRACKET_INPUT_DOT
          ? BRACKET_PHASE_ENDPOINT
          : BRACKET_PHASE_MEMBERS;
      }
      if (marker != BRACKET_INPUT_DOT) return BRACKET_PHASE_INCOMPLETE;
    }
    return base +
      (range_end ? 0 : marker * BRACKET_CLASS_STAGE_COUNT) +
      (stage != BRACKET_CLASS_EMPTY && input == (enum BracketInput)marker
          ? BRACKET_CLASS_MARKED
          : BRACKET_CLASS_FILLED);
  }
  if (phase == BRACKET_PHASE_RANGE_END && input != BRACKET_INPUT_CLOSE) {
    return input == BRACKET_INPUT_OPEN ? BRACKET_PHASE_RANGE_OPENED
                                       : BRACKET_PHASE_MEMBERS;
  }
  if (phase == BRACKET_PHASE_RANGE_OPENED) {
    if (input == BRACKET_INPUT_DOT) return BRACKET_PHASE_RANGE_SYMBOL;
    if (input == BRACKET_INPUT_EQUALS)
      return BRACKET_PHASE_CLASS + input * BRACKET_CLASS_STAGE_COUNT;
  }
  switch (input) {
    case BRACKET_INPUT_OPEN:
      return BRACKET_PHASE_OPENED;
    case BRACKET_INPUT_CLOSE:
      return phase == BRACKET_PHASE_NEGATION || phase == BRACKET_PHASE_FIRST
        ? BRACKET_PHASE_ENDPOINT
        : BRACKET_PHASE_COMPLETE;
    case BRACKET_INPUT_NEGATION:
      return phase == BRACKET_PHASE_NEGATION ? BRACKET_PHASE_FIRST
                                             : BRACKET_PHASE_ENDPOINT;
    case BRACKET_INPUT_HYPHEN:
      return phase == BRACKET_PHASE_ENDPOINT || phase == BRACKET_PHASE_OPENED
        ? BRACKET_PHASE_RANGE_END
        : BRACKET_PHASE_ENDPOINT;
    case BRACKET_INPUT_MEMBER:
      return BRACKET_PHASE_ENDPOINT;
    default:
      return phase == BRACKET_PHASE_OPENED
        ? BRACKET_PHASE_CLASS + input * BRACKET_CLASS_STAGE_COUNT
        : BRACKET_PHASE_ENDPOINT;
  }
}

static uint32_t bracket_chains_after(uint32_t chains, enum BracketInput input) {
  uint32_t next = 0;
  for (unsigned phase = 0; phase < BRACKET_PHASE_COUNT; phase += 1) {
    if ((chains & (1u << phase)) != 0) {
      unsigned after = bracket_phase_after(phase, input);
      if (after < BRACKET_PHASE_COUNT) {
        next |= (uint32_t)(1u << after);
      }
    }
  }
  return next;
}

static uint32_t
bracket_chains_after_literal(uint32_t chains, int32_t character) {
  chains = bracket_chains_after(chains, bracket_input(character));
  return character == '[' ? chains | (1u << BRACKET_PHASE_NEGATION) : chains;
}

static enum Token context_opener(const struct Scanner *scanner) {
  return scanner->context_count == 0
    ? TOKEN_COUNT
    : scanner->contexts[scanner->context_count - 1].opener;
}

static bool is_bracket_fallback_context(enum Token opener) {
  return opener == WORD_FALLBACK_LITERAL_BEGIN ||
    opener == ASSIGNMENT_FALLBACK_LITERAL_BEGIN ||
    opener == PARAMETER_FALLBACK_LITERAL_BEGIN;
}

static bool in_bracket_fallback(const struct Scanner *scanner) {
  return is_bracket_fallback_context(context_opener(scanner));
}

static uint32_t fallback_chains(const struct Scanner *scanner) {
  return in_bracket_fallback(scanner)
    ? scanner->contexts[scanner->context_count - 1].bracket_chains
    : 0;
}

static enum Token pattern_context(const struct Scanner *scanner) {
  size_t count =
    scanner->context_count - (in_bracket_fallback(scanner) ? 1 : 0);
  return count == 0 ? TOKEN_COUNT : scanner->contexts[count - 1].opener;
}

static bool word_pattern_is_filename(const struct Scanner *scanner) {
  return pattern_context(scanner) != CASE_PATTERN_START;
}

static bool
fallback_is_filename(const struct Scanner *scanner, enum Token opener) {
  return opener == WORD_FALLBACK_LITERAL_BEGIN &&
    word_pattern_is_filename(scanner);
}

static bool scan_pattern_bracket(
  const struct Scanner *scanner,
  TSLexer *lexer,
  enum PatternMode mode,
  uint32_t *chains,
  bool *complete
) {
  if (lexer->lookahead != '[') {
    return false;
  }
  struct LookaheadLexer *lookahead = (struct LookaheadLexer *)lexer;
  lexer->advance(lexer, false);
  size_t opener_end = lookahead->position;
  unsigned phase = BRACKET_PHASE_NEGATION;
  *chains = bracket_chains_after(*chains, BRACKET_INPUT_OPEN);
  while (!is_bracket_literal_boundary(lexer, mode)) {
    int32_t character = lexer->lookahead;
    if (mode == PATTERN_FILENAME && character == '/') break;
    enum BracketAtom atom =
      skip_bracket_quoted_atom(scanner, lexer, mode == PATTERN_FILENAME);
    if (atom == BRACKET_ATOM_EMPTY) continue;
    if (atom == BRACKET_ATOM_END) {
      break;
    }
    enum BracketInput input = atom == BRACKET_ATOM_MEMBER
      ? BRACKET_INPUT_MEMBER
      : bracket_input(character);
    phase = bracket_phase_after(phase, input);
    *chains = bracket_chains_after(*chains, input);
    if (phase >= BRACKET_PHASE_COUNT) {
      break;
    }
    if (atom == BRACKET_ATOM_PLAIN) {
      lexer->advance(lexer, false);
      if (assignment_tilde_follows(lexer, mode, character)) {
        break;
      }
    }
    if ((*chains & (1u << phase)) != 0) {
      break;
    }
  }
  *complete = phase == BRACKET_PHASE_COMPLETE;
  size_t end = lookahead->position;
  lookahead_seek(lookahead, opener_end);
  lexer->mark_end(lexer);
  lookahead_seek(lookahead, end);
  return true;
}

static bool scan_pattern_bracket_hyphen(TSLexer *lexer, const bool *valid) {
  lexer->advance(lexer, false);
  lexer->mark_end(lexer);
  enum Token symbol = PATTERN_BRACKET_HYPHEN;
  if (
    valid[PATTERN_BRACKET_RANGE_OPERATOR] &&
    !pattern_boundary(lexer, valid[PARAMETER_PATTERN_BRACKET_CHARACTER]) &&
    lexer->lookahead != ']'
  ) {
    bool endpoint = true;
    if (lexer->lookahead == '[') {
      lexer->advance(lexer, false);
      endpoint = lexer->lookahead != '=';
    }
    if (endpoint) {
      symbol = PATTERN_BRACKET_RANGE_OPERATOR;
    }
  }
  if (!valid[symbol]) {
    return false;
  }
  lexer->result_symbol = (TSSymbol)symbol;
  return true;
}

static bool scan_pattern_bracket_character(
  struct Scanner *scanner,
  TSLexer *lexer,
  enum Token symbol
) {
  int32_t character = lexer->lookahead;
  if (
    is_one_of(character, "[]-!^*?:.=\\") ||
    is_quote_or_expansion_start(character) ||
    pattern_boundary(lexer, symbol == PARAMETER_PATTERN_BRACKET_CHARACTER)
  ) {
    return false;
  }
  if (character == '\n' && scanner->active_frame.count > 0) {
    scanner->active_frame.at_line_start = true;
  }
  return accept_character(lexer, symbol);
}

static bool
validate_number_source(TSLexer *lexer, struct ArithmeticScan *scan) {
  struct ValidationTokenBuffer *tokens = &scan->tokens;
  bool single_token = true;

  if (lexer->lookahead == '0') {
    if (!advance_arithmetic_source(lexer, scan)) {
      return false;
    }
    if (lexer->lookahead == 'x' || lexer->lookahead == 'X') {
      if (!advance_arithmetic_source(lexer, scan)) {
        return false;
      }
      size_t digits = 0;
      while (is_hexadecimal_digit(lexer->lookahead)) {
        digits += 1;
        if (!advance_arithmetic_source(lexer, scan)) {
          return false;
        }
      }
      single_token = digits > 0;
    } else {
      while (is_decimal_digit(lexer->lookahead)) {
        if (lexer->lookahead > '7') {
          single_token = false;
        }
        if (!advance_arithmetic_source(lexer, scan)) {
          return false;
        }
      }
    }
  } else {
    while (is_decimal_digit(lexer->lookahead)) {
      if (!advance_arithmetic_source(lexer, scan)) {
        return false;
      }
    }
  }

  if (!append_validation_token(tokens, VALIDATION_TOKEN_NUMBER, 0)) {
    return false;
  }
  if (
    !single_token &&
    !append_validation_token(tokens, VALIDATION_TOKEN_NUMBER, 0)
  ) {
    return false;
  }

  if (is_name_character(lexer->lookahead)) {
    while (is_name_character(lexer->lookahead)) {
      if (!advance_arithmetic_source(lexer, scan)) {
        return false;
      }
    }
    return append_validation_token(tokens, VALIDATION_TOKEN_VARIABLE, 0);
  }
  return true;
}

static bool validate_operator_source(
  TSLexer *lexer,
  struct ArithmeticScan *scan,
  int32_t first
) {
  struct LookaheadLexer *lookahead = (struct LookaheadLexer *)lexer;
  if (!append_arithmetic_source(scan, first)) {
    return false;
  }
  int32_t second = lexer->lookahead;
  size_t position = lookahead->position;
  lexer->advance(lexer, false);
  int32_t third = lexer->lookahead;
  lookahead_seek(lookahead, position);
  size_t length;
  enum ArithmeticOperatorCategory classified =
    classify_arithmetic_operator(first, second, third, &length);
  uint8_t category = classified != ARITHMETIC_OPERATOR_CATEGORY_COUNT
    ? (uint8_t)classified
    : first == '~' ? VALIDATION_OPERATOR_TILDE
    : first == '!' ? VALIDATION_OPERATOR_BANG
                   : VALIDATION_OPERATOR_REPEATED_SIGN;
  for (; length > 1; length -= 1) {
    if (!advance_arithmetic_source(lexer, scan)) {
      return false;
    }
  }
  return append_validation_token(
    &scan->tokens,
    VALIDATION_TOKEN_OPERATOR,
    category
  );
}

static bool begin_embedded_skip(struct ArithmeticScan *scan, char closer) {
  scan->embedded_closer = closer;
  scan->embedded = ts_calloc(1, sizeof(struct EmbeddedSkip));
  return scan->embedded != NULL;
}

static enum ArithmeticValidation validate_embedded_source(
  const struct Scanner *scanner,
  TSLexer *lexer,
  struct ArithmeticScan *scan
) {
  enum ArithmeticValidation nested = !scan->embedded->started &&
      scan->embedded_closer == ')' &&
      lexer->lookahead == '('
    ? skip_ambiguous_substitution(scanner, lexer)
    : resume_embedded_construct(
        scanner,
        lexer,
        scan->embedded_closer,
        true,
        scan->embedded
      );
  if (lookahead_is_pending(lexer)) {
    return nested;
  }
  clear_embedded_skip(scan->embedded);
  ts_free(scan->embedded);
  scan->embedded = NULL;
  if (nested != ARITHMETIC_VALIDATION_VALID) {
    return nested;
  }
  return append_arithmetic_expansion(scan)
    ? ARITHMETIC_VALIDATION_VALID
    : ARITHMETIC_VALIDATION_RESOURCE_FAILURE;
}

static enum ArithmeticValidation
validate_dollar_source(TSLexer *lexer, struct ArithmeticScan *scan) {
  lexer->advance(lexer, false);
  int32_t introducer = lexer->lookahead;
  if (introducer == '(' || introducer == '{') {
    lexer->advance(lexer, false);
    return begin_embedded_skip(scan, introducer == '(' ? ')' : '}')
      ? ARITHMETIC_VALIDATION_VALID
      : ARITHMETIC_VALIDATION_RESOURCE_FAILURE;
  }
  if (!skip_parameter_reference(lexer)) {
    return lexer_at_eof(lexer) ? ARITHMETIC_VALIDATION_INCOMPLETE
                               : ARITHMETIC_VALIDATION_INVALID;
  }
  return append_arithmetic_expansion(scan)
    ? ARITHMETIC_VALIDATION_VALID
    : ARITHMETIC_VALIDATION_RESOURCE_FAILURE;
}

static enum ArithmeticValidation validate_arithmetic_content(
  const struct Scanner *scanner,
  TSLexer *lexer,
  struct ArithmeticScan *scan
) {
  struct ValidationTokenBuffer *tokens = &scan->tokens;

  while (true) {
    if (scan->embedded != NULL) {
      enum ArithmeticValidation nested =
        validate_embedded_source(scanner, lexer, scan);
      if (
        lookahead_is_pending(lexer) || nested != ARITHMETIC_VALIDATION_VALID
      ) {
        return nested;
      }
      continue;
    }
    int32_t character = lexer->lookahead;

    if (character == '\\') {
      return ARITHMETIC_VALIDATION_INVALID;
    }

    if (lexer_at_eof(lexer)) {
      return ARITHMETIC_VALIDATION_INCOMPLETE;
    }

    if (character == '\'' || character == '"') {
      scan->has_quote = true;
      lexer->advance(lexer, false);
      continue;
    }

    if (arithmetic_whitespace(character)) {
      if (!append_arithmetic_source(scan, character)) {
        return ARITHMETIC_VALIDATION_RESOURCE_FAILURE;
      }
      lexer->advance(lexer, false);
      continue;
    }

    if (character == '(') {
      scan->group_depth += 1;
      if (
        !advance_arithmetic_source(lexer, scan) ||
        !append_validation_token(tokens, VALIDATION_TOKEN_LEFT_PARENTHESIS, 0)
      ) {
        return ARITHMETIC_VALIDATION_RESOURCE_FAILURE;
      }
      continue;
    }

    if (character == ')') {
      lexer->advance(lexer, false);
      if (scan->group_depth > 0) {
        scan->group_depth -= 1;
        if (
          !append_arithmetic_source(scan, ')') ||
          !append_validation_token(
            tokens,
            VALIDATION_TOKEN_RIGHT_PARENTHESIS,
            0
          )
        ) {
          return ARITHMETIC_VALIDATION_RESOURCE_FAILURE;
        }
        continue;
      }

      if (lexer_at_eof(lexer)) {
        return ARITHMETIC_VALIDATION_INCOMPLETE;
      }
      return lexer->lookahead == ')' ? ARITHMETIC_VALIDATION_VALID
                                     : ARITHMETIC_VALIDATION_INVALID;
    }

    if (is_decimal_digit(character)) {
      if (!validate_number_source(lexer, scan)) {
        return ARITHMETIC_VALIDATION_RESOURCE_FAILURE;
      }
      continue;
    }

    if (is_name_start_character(character)) {
      while (is_name_character(lexer->lookahead)) {
        if (!advance_arithmetic_source(lexer, scan)) {
          return ARITHMETIC_VALIDATION_RESOURCE_FAILURE;
        }
      }
      if (!append_validation_token(tokens, VALIDATION_TOKEN_VARIABLE, 0)) {
        return ARITHMETIC_VALIDATION_RESOURCE_FAILURE;
      }
      continue;
    }

    if (character == '$') {
      enum ArithmeticValidation dollar = validate_dollar_source(lexer, scan);
      if (dollar != ARITHMETIC_VALIDATION_VALID) {
        return dollar;
      }
      continue;
    }

    if (character == '`') {
      lexer->advance(lexer, false);
      if (!begin_embedded_skip(scan, '`')) {
        return ARITHMETIC_VALIDATION_RESOURCE_FAILURE;
      }
      continue;
    }

    if (is_arithmetic_operator_start(character) || character == '~') {
      lexer->advance(lexer, false);
      if (!validate_operator_source(lexer, scan, character)) {
        return ARITHMETIC_VALIDATION_RESOURCE_FAILURE;
      }
      continue;
    }

    return ARITHMETIC_VALIDATION_INVALID;
  }
}

static bool validation_token_is_operator(
  const struct ValidationTokenBuffer *tokens,
  size_t index,
  uint8_t category
) {
  return (
    index < tokens->length &&
    tokens->data[index].kind == VALIDATION_TOKEN_OPERATOR &&
    tokens->data[index].category == category
  );
}

enum StructuredContext {
  STRUCTURED_CONTEXT_GROUP,
  STRUCTURED_CONTEXT_TERNARY,
};

static size_t structured_assignment_head_end(
  const struct ValidationTokenBuffer *tokens,
  size_t index
) {
  size_t opens = 0;
  while (
    index < tokens->length &&
    tokens->data[index].kind == VALIDATION_TOKEN_LEFT_PARENTHESIS
  ) {
    index += 1;
    opens += 1;
  }
  if (
    index >= tokens->length ||
    tokens->data[index].kind != VALIDATION_TOKEN_VARIABLE
  ) {
    return SIZE_MAX;
  }
  index += 1;
  while (
    opens > 0 &&
    index < tokens->length &&
    tokens->data[index].kind == VALIDATION_TOKEN_RIGHT_PARENTHESIS
  ) {
    index += 1;
    opens -= 1;
  }
  if (
    opens > 0 ||
    !validation_token_is_operator(
      tokens,
      index,
      ARITHMETIC_OPERATOR_CATEGORY_ASSIGNMENT
    )
  ) {
    return SIZE_MAX;
  }
  return index + 1;
}

static bool push_structured_context(
  uint8_t **contexts,
  size_t *count,
  size_t *capacity,
  enum StructuredContext context
) {
  uint8_t *grown = source_grow(*contexts, capacity, *count, sizeof(**contexts));
  if (grown == NULL) {
    return false;
  }
  *contexts = grown;
  (*contexts)[*count] = (uint8_t)context;
  *count += 1;
  return true;
}

static enum ArithmeticValidation
validate_structured_expression(const struct ValidationTokenBuffer *tokens) {
  uint8_t *contexts = NULL;
  size_t context_count = 0;
  size_t context_capacity = 0;
  size_t index = 0;
  bool expecting_operand = true;
  bool at_expression_start = true;
  bool valid = true;

  while (index < tokens->length) {
    const struct ValidationToken *token = &tokens->data[index];

    if (expecting_operand) {
      if (at_expression_start) {
        size_t after_head = structured_assignment_head_end(tokens, index);
        if (after_head != SIZE_MAX) {
          index = after_head;
          continue;
        }
      }
      if (
        token->kind == VALIDATION_TOKEN_NUMBER ||
        token->kind == VALIDATION_TOKEN_VARIABLE ||
        token->kind == VALIDATION_TOKEN_EXPANSION
      ) {
        expecting_operand = false;
        index += 1;
        continue;
      }
      if (token->kind == VALIDATION_TOKEN_LEFT_PARENTHESIS) {
        if (!push_structured_context(
              &contexts,
              &context_count,
              &context_capacity,
              STRUCTURED_CONTEXT_GROUP
            )) {
          ts_free(contexts);
          return ARITHMETIC_VALIDATION_RESOURCE_FAILURE;
        }
        at_expression_start = true;
        index += 1;
        continue;
      }
      if (
        token->kind == VALIDATION_TOKEN_OPERATOR &&
        (token->category == ARITHMETIC_OPERATOR_CATEGORY_ADDITIVE ||
          token->category == VALIDATION_OPERATOR_BANG ||
          token->category == VALIDATION_OPERATOR_TILDE)
      ) {
        at_expression_start = false;
        index += 1;
        continue;
      }
      valid = false;
      break;
    }

    if (token->kind == VALIDATION_TOKEN_RIGHT_PARENTHESIS) {
      if (
        context_count == 0 ||
        contexts[context_count - 1] != STRUCTURED_CONTEXT_GROUP
      ) {
        valid = false;
        break;
      }
      context_count -= 1;
      index += 1;
      continue;
    }
    if (token->kind != VALIDATION_TOKEN_OPERATOR) {
      valid = false;
      break;
    }
    if (
      token->category >= ARITHMETIC_OPERATOR_CATEGORY_LOGICAL_OR &&
      token->category <= ARITHMETIC_OPERATOR_CATEGORY_MULTIPLICATIVE
    ) {
      expecting_operand = true;
      at_expression_start = false;
      index += 1;
      continue;
    }
    if (token->category == ARITHMETIC_OPERATOR_CATEGORY_QUESTION) {
      if (!push_structured_context(
            &contexts,
            &context_count,
            &context_capacity,
            STRUCTURED_CONTEXT_TERNARY
          )) {
        ts_free(contexts);
        return ARITHMETIC_VALIDATION_RESOURCE_FAILURE;
      }
      expecting_operand = true;
      at_expression_start = true;
      index += 1;
      continue;
    }
    if (token->category == ARITHMETIC_OPERATOR_CATEGORY_COLON) {
      if (
        context_count == 0 ||
        contexts[context_count - 1] != STRUCTURED_CONTEXT_TERNARY
      ) {
        valid = false;
        break;
      }
      context_count -= 1;
      expecting_operand = true;
      at_expression_start = false;
      index += 1;
      continue;
    }
    valid = false;
    break;
  }

  valid = valid && !expecting_operand && context_count == 0;
  ts_free(contexts);
  return valid ? ARITHMETIC_VALIDATION_VALID : ARITHMETIC_VALIDATION_INVALID;
}

static bool finish_command_substitution_body_begin(
  struct Scanner *scanner,
  TSLexer *lexer
) {
  scanner->substitution_depth += 1;
  if (!scanner_state_fits(scanner)) {
    scanner->substitution_depth -= 1;
    return false;
  }
  lexer->result_symbol = COMMAND_SUBSTITUTION_BODY_BEGIN;
  return true;
}

enum DynamicArithmeticToken {
  DYNAMIC_ARITHMETIC_NAME,
  DYNAMIC_ARITHMETIC_NUMBER,
  DYNAMIC_ARITHMETIC_LEFT,
  DYNAMIC_ARITHMETIC_RIGHT,
  DYNAMIC_ARITHMETIC_UNARY_OPERATOR,
  DYNAMIC_ARITHMETIC_BINARY_OPERATOR,
  DYNAMIC_ARITHMETIC_ASSIGNMENT_OPERATOR,
  DYNAMIC_ARITHMETIC_QUESTION,
  DYNAMIC_ARITHMETIC_COLON,
  DYNAMIC_ARITHMETIC_TOKEN_COUNT,
  DYNAMIC_ARITHMETIC_START = DYNAMIC_ARITHMETIC_TOKEN_COUNT,
  DYNAMIC_ARITHMETIC_ASSIGNMENT,
  DYNAMIC_ARITHMETIC_CONDITIONAL,
  DYNAMIC_ARITHMETIC_BINARY,
  DYNAMIC_ARITHMETIC_UNARY,
  DYNAMIC_ARITHMETIC_PRIMARY,
  DYNAMIC_ARITHMETIC_LVALUE,
  DYNAMIC_ARITHMETIC_SYMBOL_COUNT,
};

enum DynamicArithmeticLexState {
  DYNAMIC_LEX_START,
  DYNAMIC_LEX_NAME,
  DYNAMIC_LEX_ZERO,
  DYNAMIC_LEX_OCTAL,
  DYNAMIC_LEX_DECIMAL,
  DYNAMIC_LEX_HEX_PREFIX,
  DYNAMIC_LEX_HEX,
  DYNAMIC_LEX_PLUS,
  DYNAMIC_LEX_MINUS,
  DYNAMIC_LEX_BANG,
  DYNAMIC_LEX_TILDE,
  DYNAMIC_LEX_STAR,
  DYNAMIC_LEX_SLASH,
  DYNAMIC_LEX_PERCENT,
  DYNAMIC_LEX_EQUALS,
  DYNAMIC_LEX_LESS,
  DYNAMIC_LEX_GREATER,
  DYNAMIC_LEX_AMPERSAND,
  DYNAMIC_LEX_PIPE,
  DYNAMIC_LEX_CARET,
  DYNAMIC_LEX_BINARY,
  DYNAMIC_LEX_LEFT_SHIFT,
  DYNAMIC_LEX_RIGHT_SHIFT,
  DYNAMIC_LEX_ASSIGNMENT,
  DYNAMIC_LEX_LEFT,
  DYNAMIC_LEX_RIGHT,
  DYNAMIC_LEX_QUESTION,
  DYNAMIC_LEX_COLON,
};

enum {
  DYNAMIC_LEX_STOP = -1,
  DYNAMIC_LEX_INVALID = -2,
};

struct DynamicArithmeticVertex {
  size_t position;
  size_t edge;
};

struct DynamicArithmeticEdge {
  size_t target;
  size_t next;
  uint16_t tokens;
};

struct DynamicArithmeticLexItem {
  size_t position;
  uint8_t state;
};

struct DynamicArithmeticGraph {
  const int32_t *source;
  size_t length;
  size_t required_end;
  struct DynamicArithmeticVertex *vertices;
  size_t vertex_count;
  size_t vertex_capacity;
  struct DynamicArithmeticEdge *edges;
  size_t edge_count;
  size_t edge_capacity;
  size_t *vertex_ids;
  uint64_t *visited;
  uint16_t *emitted;
  size_t *endpoints;
  size_t endpoint_count;
  size_t endpoint_capacity;
  struct DynamicArithmeticLexItem *pending;
  size_t pending_count;
  size_t pending_capacity;
  bool valid;
};

static int dynamic_arithmetic_lex(uint8_t state, int32_t character) {
  bool name = is_name_start_character(character);
  bool digit = is_decimal_digit(character);
  switch (state) {
    case DYNAMIC_LEX_START:
      if (arithmetic_whitespace(character)) {
        return DYNAMIC_LEX_START;
      }
      if (name) {
        return DYNAMIC_LEX_NAME;
      }
      if (digit) {
        return character == '0' ? DYNAMIC_LEX_ZERO : DYNAMIC_LEX_DECIMAL;
      }
      switch (character) {
        case '+':
          return DYNAMIC_LEX_PLUS;
        case '-':
          return DYNAMIC_LEX_MINUS;
        case '!':
          return DYNAMIC_LEX_BANG;
        case '~':
          return DYNAMIC_LEX_TILDE;
        case '*':
          return DYNAMIC_LEX_STAR;
        case '/':
          return DYNAMIC_LEX_SLASH;
        case '%':
          return DYNAMIC_LEX_PERCENT;
        case '=':
          return DYNAMIC_LEX_EQUALS;
        case '<':
          return DYNAMIC_LEX_LESS;
        case '>':
          return DYNAMIC_LEX_GREATER;
        case '&':
          return DYNAMIC_LEX_AMPERSAND;
        case '|':
          return DYNAMIC_LEX_PIPE;
        case '^':
          return DYNAMIC_LEX_CARET;
        case '(':
          return DYNAMIC_LEX_LEFT;
        case ')':
          return DYNAMIC_LEX_RIGHT;
        case '?':
          return DYNAMIC_LEX_QUESTION;
        case ':':
          return DYNAMIC_LEX_COLON;
        default:
          return DYNAMIC_LEX_INVALID;
      }
    case DYNAMIC_LEX_NAME:
      return name || digit ? DYNAMIC_LEX_NAME : DYNAMIC_LEX_STOP;
    case DYNAMIC_LEX_ZERO:
      if (character == 'x' || character == 'X') {
        return DYNAMIC_LEX_HEX_PREFIX;
      }
      if (digit && character <= '7') {
        return DYNAMIC_LEX_OCTAL;
      }
      return name || digit ? DYNAMIC_LEX_INVALID : DYNAMIC_LEX_STOP;
    case DYNAMIC_LEX_OCTAL:
      if (digit && character <= '7') {
        return DYNAMIC_LEX_OCTAL;
      }
      return name || digit ? DYNAMIC_LEX_INVALID : DYNAMIC_LEX_STOP;
    case DYNAMIC_LEX_DECIMAL:
      if (digit) {
        return DYNAMIC_LEX_DECIMAL;
      }
      return name ? DYNAMIC_LEX_INVALID : DYNAMIC_LEX_STOP;
    case DYNAMIC_LEX_HEX_PREFIX:
      return is_hexadecimal_digit(character) ? DYNAMIC_LEX_HEX
                                             : DYNAMIC_LEX_INVALID;
    case DYNAMIC_LEX_HEX:
      if (is_hexadecimal_digit(character)) {
        return DYNAMIC_LEX_HEX;
      }
      return name || digit ? DYNAMIC_LEX_INVALID : DYNAMIC_LEX_STOP;
    case DYNAMIC_LEX_PLUS:
    case DYNAMIC_LEX_MINUS:
      if (character == (state == DYNAMIC_LEX_PLUS ? '+' : '-')) {
        return DYNAMIC_LEX_INVALID;
      }
      return character == '=' ? DYNAMIC_LEX_ASSIGNMENT : DYNAMIC_LEX_STOP;
    case DYNAMIC_LEX_BANG:
    case DYNAMIC_LEX_EQUALS:
      return character == '=' ? DYNAMIC_LEX_BINARY : DYNAMIC_LEX_STOP;
    case DYNAMIC_LEX_STAR:
    case DYNAMIC_LEX_SLASH:
    case DYNAMIC_LEX_PERCENT:
    case DYNAMIC_LEX_CARET:
    case DYNAMIC_LEX_LEFT_SHIFT:
    case DYNAMIC_LEX_RIGHT_SHIFT:
      return character == '=' ? DYNAMIC_LEX_ASSIGNMENT : DYNAMIC_LEX_STOP;
    case DYNAMIC_LEX_LESS:
    case DYNAMIC_LEX_GREATER:
      if (character == '=') {
        return DYNAMIC_LEX_BINARY;
      }
      if (character == (state == DYNAMIC_LEX_LESS ? '<' : '>')) {
        return state == DYNAMIC_LEX_LESS ? DYNAMIC_LEX_LEFT_SHIFT
                                         : DYNAMIC_LEX_RIGHT_SHIFT;
      }
      return DYNAMIC_LEX_STOP;
    case DYNAMIC_LEX_AMPERSAND:
    case DYNAMIC_LEX_PIPE:
      if (character == '=') {
        return DYNAMIC_LEX_ASSIGNMENT;
      }
      return character == (state == DYNAMIC_LEX_AMPERSAND ? '&' : '|')
        ? DYNAMIC_LEX_BINARY
        : DYNAMIC_LEX_STOP;
    default:
      return DYNAMIC_LEX_STOP;
  }
}

static uint16_t dynamic_arithmetic_token(uint8_t state) {
  unsigned token;
  switch (state) {
    case DYNAMIC_LEX_NAME:
      token = DYNAMIC_ARITHMETIC_NAME;
      break;
    case DYNAMIC_LEX_ZERO:
    case DYNAMIC_LEX_OCTAL:
    case DYNAMIC_LEX_DECIMAL:
    case DYNAMIC_LEX_HEX:
      token = DYNAMIC_ARITHMETIC_NUMBER;
      break;
    case DYNAMIC_LEX_PLUS:
    case DYNAMIC_LEX_MINUS:
      return (uint16_t)((1u << DYNAMIC_ARITHMETIC_UNARY_OPERATOR) |
        (1u << DYNAMIC_ARITHMETIC_BINARY_OPERATOR));
    case DYNAMIC_LEX_BANG:
    case DYNAMIC_LEX_TILDE:
      token = DYNAMIC_ARITHMETIC_UNARY_OPERATOR;
      break;
    case DYNAMIC_LEX_EQUALS:
    case DYNAMIC_LEX_ASSIGNMENT:
      token = DYNAMIC_ARITHMETIC_ASSIGNMENT_OPERATOR;
      break;
    case DYNAMIC_LEX_STAR:
    case DYNAMIC_LEX_SLASH:
    case DYNAMIC_LEX_PERCENT:
    case DYNAMIC_LEX_LESS:
    case DYNAMIC_LEX_GREATER:
    case DYNAMIC_LEX_AMPERSAND:
    case DYNAMIC_LEX_PIPE:
    case DYNAMIC_LEX_CARET:
    case DYNAMIC_LEX_BINARY:
    case DYNAMIC_LEX_LEFT_SHIFT:
    case DYNAMIC_LEX_RIGHT_SHIFT:
      token = DYNAMIC_ARITHMETIC_BINARY_OPERATOR;
      break;
    case DYNAMIC_LEX_LEFT:
      token = DYNAMIC_ARITHMETIC_LEFT;
      break;
    case DYNAMIC_LEX_RIGHT:
      token = DYNAMIC_ARITHMETIC_RIGHT;
      break;
    case DYNAMIC_LEX_QUESTION:
      token = DYNAMIC_ARITHMETIC_QUESTION;
      break;
    case DYNAMIC_LEX_COLON:
      token = DYNAMIC_ARITHMETIC_COLON;
      break;
    default:
      return 0;
  }
  return (uint16_t)(1u << token);
}

static size_t dynamic_arithmetic_boundary(
  const struct DynamicArithmeticGraph *graph,
  size_t position
) {
  while (
    position < graph->length && arithmetic_whitespace(graph->source[position])
  ) {
    position += 1;
  }
  return position;
}

static size_t dynamic_arithmetic_after_hole(
  const struct DynamicArithmeticGraph *graph,
  size_t position
) {
  do {
    position += 1;
  } while (position < graph->length && graph->source[position] == -1);
  return position;
}

static bool dynamic_arithmetic_vertex(
  struct DynamicArithmeticGraph *graph,
  size_t position,
  size_t *id
) {
  position = dynamic_arithmetic_boundary(graph, position);
  if (graph->vertex_ids[position] == SIZE_MAX) {
    struct DynamicArithmeticVertex *vertices = source_grow(
      graph->vertices,
      &graph->vertex_capacity,
      graph->vertex_count,
      sizeof(*graph->vertices)
    );
    if (vertices == NULL) {
      return false;
    }
    graph->vertices = vertices;
    graph->vertex_ids[position] = graph->vertex_count;
    graph->vertices[graph->vertex_count++] =
      (struct DynamicArithmeticVertex){position, SIZE_MAX};
  }
  *id = graph->vertex_ids[position];
  return true;
}

static bool dynamic_arithmetic_edge(
  struct DynamicArithmeticGraph *graph,
  size_t origin,
  size_t position,
  uint16_t tokens
) {
  size_t target;
  if (!dynamic_arithmetic_vertex(graph, position, &target)) {
    return false;
  }
  struct DynamicArithmeticEdge *edges = source_grow(
    graph->edges,
    &graph->edge_capacity,
    graph->edge_count,
    sizeof(*graph->edges)
  );
  if (edges == NULL) {
    return false;
  }
  graph->edges = edges;
  graph->edges[graph->edge_count] = (struct DynamicArithmeticEdge){
    target,
    graph->vertices[origin].edge,
    tokens,
  };
  graph->vertices[origin].edge = graph->edge_count++;
  return true;
}

static bool dynamic_arithmetic_enqueue(
  struct DynamicArithmeticGraph *graph,
  size_t position,
  uint8_t state
) {
  if (state == DYNAMIC_LEX_START) {
    position = dynamic_arithmetic_boundary(graph, position);
  }
  uint64_t bit = UINT64_C(1) << state;
  if ((graph->visited[position] & bit) != 0) {
    return true;
  }
  struct DynamicArithmeticLexItem *pending = source_grow(
    graph->pending,
    &graph->pending_capacity,
    graph->pending_count,
    sizeof(*graph->pending)
  );
  if (pending == NULL) {
    return false;
  }
  graph->pending = pending;
  graph->visited[position] |= bit;
  graph->pending[graph->pending_count++] =
    (struct DynamicArithmeticLexItem){position, state};
  return true;
}

static bool dynamic_arithmetic_emit(
  struct DynamicArithmeticGraph *graph,
  size_t origin,
  size_t position,
  uint8_t state
) {
  uint16_t tokens = dynamic_arithmetic_token(state);
  if (tokens == 0) {
    return true;
  }
  position = dynamic_arithmetic_boundary(graph, position);
  if (
    origin == 0 &&
    position >= graph->required_end &&
    (tokens &
      ((1u << DYNAMIC_ARITHMETIC_NAME) | (1u << DYNAMIC_ARITHMETIC_NUMBER))) !=
      0
  ) {
    graph->valid = true;
    return true;
  }
  if (graph->emitted[position] == 0) {
    size_t *endpoints = source_grow(
      graph->endpoints,
      &graph->endpoint_capacity,
      graph->endpoint_count,
      sizeof(*graph->endpoints)
    );
    if (endpoints == NULL) {
      return false;
    }
    graph->endpoints = endpoints;
    graph->endpoints[graph->endpoint_count++] = position;
  }
  graph->emitted[position] |= tokens;
  return true;
}

static bool
dynamic_arithmetic_build_graph(struct DynamicArithmeticGraph *graph) {
  size_t initial;
  if (!dynamic_arithmetic_vertex(graph, 0, &initial)) {
    return false;
  }
  for (size_t origin = 0; origin < graph->vertex_count; origin += 1) {
    size_t position = graph->vertices[origin].position;
    if (
      position < graph->length &&
      graph->source[position] == -1 &&
      !dynamic_arithmetic_edge(
        graph,
        origin,
        dynamic_arithmetic_after_hole(graph, position),
        0
      )
    ) {
      return false;
    }
    for (size_t index = 0; index < graph->pending_count; index += 1) {
      graph->visited[graph->pending[index].position] = 0;
    }
    graph->pending_count = 0;
    graph->endpoint_count = 0;
    if (!dynamic_arithmetic_enqueue(graph, position, DYNAMIC_LEX_START)) {
      return false;
    }
    for (size_t index = 0; index < graph->pending_count; index += 1) {
      struct DynamicArithmeticLexItem item = graph->pending[index];
      bool hole =
        item.position < graph->length && graph->source[item.position] == -1;
      int next = item.position == graph->length || hole
        ? DYNAMIC_LEX_STOP
        : dynamic_arithmetic_lex(item.state, graph->source[item.position]);
      if (
        next == DYNAMIC_LEX_STOP &&
        !dynamic_arithmetic_emit(graph, origin, item.position, item.state)
      ) {
        return false;
      }
      if (hole) {
        if (
          item.state != DYNAMIC_LEX_START &&
          !dynamic_arithmetic_enqueue(
            graph,
            dynamic_arithmetic_after_hole(graph, item.position),
            item.state
          )
        ) {
          return false;
        }
        for (int32_t character = 1; character < 128; character += 1) {
          int after = dynamic_arithmetic_lex(item.state, character);
          if (
            after >= 0 &&
            !dynamic_arithmetic_enqueue(graph, item.position, (uint8_t)after)
          ) {
            return false;
          }
        }
      } else if (
        next >= 0 &&
        !dynamic_arithmetic_enqueue(graph, item.position + 1, (uint8_t)next)
      ) {
        return false;
      }
      if (graph->valid) {
        return true;
      }
    }
    for (size_t index = 0; index < graph->endpoint_count; index += 1) {
      size_t endpoint = graph->endpoints[index];
      uint16_t tokens = graph->emitted[endpoint];
      graph->emitted[endpoint] = 0;
      if (!dynamic_arithmetic_edge(graph, origin, endpoint, tokens)) {
        return false;
      }
    }
  }
  return true;
}

struct DynamicArithmeticRule {
  uint8_t left;
  uint8_t length;
  uint8_t right[5];
};

static const struct DynamicArithmeticRule dynamic_arithmetic_rules[] = {
  {DYNAMIC_ARITHMETIC_START, 1, {DYNAMIC_ARITHMETIC_ASSIGNMENT}},
  {DYNAMIC_ARITHMETIC_ASSIGNMENT, 1, {DYNAMIC_ARITHMETIC_CONDITIONAL}},
  {DYNAMIC_ARITHMETIC_ASSIGNMENT,
    3,
    {DYNAMIC_ARITHMETIC_LVALUE,
      DYNAMIC_ARITHMETIC_ASSIGNMENT_OPERATOR,
      DYNAMIC_ARITHMETIC_ASSIGNMENT}},
  {DYNAMIC_ARITHMETIC_CONDITIONAL, 1, {DYNAMIC_ARITHMETIC_BINARY}},
  {DYNAMIC_ARITHMETIC_CONDITIONAL,
    5,
    {DYNAMIC_ARITHMETIC_BINARY,
      DYNAMIC_ARITHMETIC_QUESTION,
      DYNAMIC_ARITHMETIC_ASSIGNMENT,
      DYNAMIC_ARITHMETIC_COLON,
      DYNAMIC_ARITHMETIC_CONDITIONAL}},
  {DYNAMIC_ARITHMETIC_BINARY, 1, {DYNAMIC_ARITHMETIC_UNARY}},
  {DYNAMIC_ARITHMETIC_BINARY,
    3,
    {DYNAMIC_ARITHMETIC_UNARY,
      DYNAMIC_ARITHMETIC_BINARY_OPERATOR,
      DYNAMIC_ARITHMETIC_BINARY}},
  {DYNAMIC_ARITHMETIC_UNARY, 1, {DYNAMIC_ARITHMETIC_PRIMARY}},
  {DYNAMIC_ARITHMETIC_UNARY,
    2,
    {DYNAMIC_ARITHMETIC_UNARY_OPERATOR, DYNAMIC_ARITHMETIC_UNARY}},
  {DYNAMIC_ARITHMETIC_PRIMARY, 1, {DYNAMIC_ARITHMETIC_NUMBER}},
  {DYNAMIC_ARITHMETIC_PRIMARY, 1, {DYNAMIC_ARITHMETIC_NAME}},
  {DYNAMIC_ARITHMETIC_PRIMARY,
    3,
    {DYNAMIC_ARITHMETIC_LEFT,
      DYNAMIC_ARITHMETIC_ASSIGNMENT,
      DYNAMIC_ARITHMETIC_RIGHT}},
  {DYNAMIC_ARITHMETIC_LVALUE, 1, {DYNAMIC_ARITHMETIC_NAME}},
  {DYNAMIC_ARITHMETIC_LVALUE,
    3,
    {DYNAMIC_ARITHMETIC_LEFT,
      DYNAMIC_ARITHMETIC_LVALUE,
      DYNAMIC_ARITHMETIC_RIGHT}},
};

static uint8_t dynamic_arithmetic_symbol(
  const struct DynamicArithmeticRule *rule,
  size_t dot
) {
  return rule->right[rule->length - dot - 1];
}

struct DynamicArithmeticProjection {
  uint8_t *visited;
  size_t *pending;
  size_t count;
  size_t capacity;
};

static bool dynamic_arithmetic_project_enqueue(
  struct DynamicArithmeticProjection *projection,
  size_t state
) {
  if (projection->visited[state] != 0) {
    return true;
  }
  size_t *pending = source_grow(
    projection->pending,
    &projection->capacity,
    projection->count,
    sizeof(*projection->pending)
  );
  if (pending == NULL) {
    return false;
  }
  projection->pending = pending;
  projection->visited[state] = 1;
  projection->pending[projection->count++] = state;
  return true;
}

static enum ArithmeticValidation
dynamic_arithmetic_project_graph(const struct DynamicArithmeticGraph *graph) {
  enum {
    rule_count = sizeof(dynamic_arithmetic_rules) /
      sizeof(dynamic_arithmetic_rules[0]),
    maximum_states = rule_count *
      (sizeof(dynamic_arithmetic_rules[0].right) + 1),
  };
  size_t starts[rule_count];
  uint8_t rules[maximum_states];
  uint8_t dots[maximum_states];
  size_t state_count = 0;
  for (size_t rule = 0; rule < rule_count; rule += 1) {
    starts[rule] = state_count;
    for (
      uint8_t dot = 0; dot <= dynamic_arithmetic_rules[rule].length; dot += 1
    ) {
      rules[state_count] = (uint8_t)rule;
      dots[state_count++] = dot;
    }
  }
  struct DynamicArithmeticProjection projection = {0};
  enum ArithmeticValidation result = ARITHMETIC_VALIDATION_RESOURCE_FAILURE;
  if (graph->vertex_count > SIZE_MAX / state_count) {
    return result;
  }
  projection.visited = ts_calloc(graph->vertex_count * state_count, 1);
  if (
    projection.visited == NULL ||
    !dynamic_arithmetic_project_enqueue(&projection, 0)
  ) {
    goto finish;
  }
  for (size_t index = 0; index < projection.count; index += 1) {
    size_t vertex = projection.pending[index] / state_count;
    size_t state = projection.pending[index] % state_count;
    const struct DynamicArithmeticRule *rule =
      &dynamic_arithmetic_rules[rules[state]];
    uint8_t dot = dots[state];
    if (
      state == dynamic_arithmetic_rules[0].length &&
      graph->vertices[vertex].position >= graph->required_end
    ) {
      result = ARITHMETIC_VALIDATION_VALID;
      goto finish;
    }
    bool complete = dot == rule->length;
    uint8_t symbol = complete ? DYNAMIC_ARITHMETIC_SYMBOL_COUNT
                              : dynamic_arithmetic_symbol(rule, dot);
    for (
      size_t edge = graph->vertices[vertex].edge; edge != SIZE_MAX;
      edge = graph->edges[edge].next
    ) {
      struct DynamicArithmeticEdge transition = graph->edges[edge];
      if (transition.tokens == 0) {
        if (!dynamic_arithmetic_project_enqueue(
              &projection,
              transition.target * state_count + state
            )) {
          goto finish;
        }
      } else if (
        symbol < DYNAMIC_ARITHMETIC_TOKEN_COUNT &&
        (transition.tokens & (1u << symbol)) != 0 &&
        !dynamic_arithmetic_project_enqueue(
          &projection,
          transition.target * state_count + state + 1
        )
      ) {
        goto finish;
      }
    }
    for (size_t candidate = 0; candidate < rule_count; candidate += 1) {
      const struct DynamicArithmeticRule *target =
        &dynamic_arithmetic_rules[candidate];
      if (complete) {
        for (size_t position = 0; position < target->length; position += 1) {
          if (
            dynamic_arithmetic_symbol(target, position) == rule->left &&
            !dynamic_arithmetic_project_enqueue(
              &projection,
              vertex * state_count + starts[candidate] + position + 1
            )
          ) {
            goto finish;
          }
        }
      } else if (
        symbol == target->left &&
        !dynamic_arithmetic_project_enqueue(
          &projection,
          vertex * state_count + starts[candidate]
        )
      ) {
        goto finish;
      }
    }
  }
  result = ARITHMETIC_VALIDATION_INVALID;
finish:
  ts_free(projection.visited);
  ts_free(projection.pending);
  return result;
}

struct DynamicArithmeticItem {
  size_t vertex;
  size_t origin;
  size_t next;
  uint8_t rule;
  uint8_t dot;
};

struct DynamicArithmeticCompletion {
  size_t vertex;
  size_t origin;
  size_t next;
  uint8_t symbol;
};

struct DynamicArithmeticChart {
  const struct DynamicArithmeticGraph *graph;
  struct DynamicArithmeticItem *items;
  size_t item_count;
  size_t item_capacity;
  size_t *heads;
  size_t *hash;
  size_t hash_capacity;
  struct DynamicArithmeticCompletion *completions;
  size_t completion_count;
  size_t completion_capacity;
  size_t *completion_hash;
  size_t completion_hash_capacity;
  size_t *completed;
  size_t *pending;
  size_t pending_count;
  size_t pending_capacity;
};

static bool dynamic_arithmetic_precedes(
  const struct DynamicArithmeticChart *chart,
  size_t first,
  size_t second
) {
  size_t left = chart->graph->vertices[chart->items[first].vertex].position;
  size_t right = chart->graph->vertices[chart->items[second].vertex].position;
  return left > right || (left == right && first < second);
}

static size_t dynamic_arithmetic_next(struct DynamicArithmeticChart *chart) {
  size_t result = chart->pending[0];
  size_t replacement = chart->pending[--chart->pending_count];
  size_t position = 0;
  while (position < chart->pending_count / 2) {
    size_t child = position * 2 + 1;
    if (
      child + 1 < chart->pending_count &&
      dynamic_arithmetic_precedes(
        chart,
        chart->pending[child + 1],
        chart->pending[child]
      )
    ) {
      child += 1;
    }
    if (
      dynamic_arithmetic_precedes(chart, replacement, chart->pending[child])
    ) {
      break;
    }
    chart->pending[position] = chart->pending[child];
    position = child;
  }
  if (chart->pending_count > 0) {
    chart->pending[position] = replacement;
  }
  return result;
}

static size_t dynamic_arithmetic_hash_key(
  size_t vertex,
  size_t origin,
  uint8_t rule,
  uint8_t dot
) {
  uint64_t hash = (uint64_t)vertex * UINT64_C(0x9e3779b97f4a7c15);
  hash ^= (uint64_t)origin * UINT64_C(0xbf58476d1ce4e5b9);
  hash ^= (((uint64_t)rule << 8) | dot) * UINT64_C(0x94d049bb133111eb);
  hash = (hash ^ (hash >> 30)) * UINT64_C(0xbf58476d1ce4e5b9);
  hash = (hash ^ (hash >> 27)) * UINT64_C(0x94d049bb133111eb);
  return (size_t)(hash ^ (hash >> 31));
}

static size_t dynamic_arithmetic_item_key(
  const struct DynamicArithmeticChart *chart,
  size_t index
) {
  const struct DynamicArithmeticItem *item = &chart->items[index];
  return dynamic_arithmetic_hash_key(
    item->vertex,
    item->origin,
    item->rule,
    item->dot
  );
}

static size_t dynamic_arithmetic_completion_key(
  const struct DynamicArithmeticChart *chart,
  size_t index
) {
  const struct DynamicArithmeticCompletion *completion =
    &chart->completions[index];
  return dynamic_arithmetic_hash_key(
    completion->vertex,
    completion->origin,
    completion->symbol,
    0
  );
}

static bool dynamic_arithmetic_rehash(
  size_t **hash,
  size_t *capacity,
  size_t count,
  size_t (*key)(const struct DynamicArithmeticChart *, size_t),
  const struct DynamicArithmeticChart *chart
) {
  if (count < *capacity / 2) {
    return true;
  }
  size_t next = *capacity == 0 ? 256 : *capacity * 2;
  if (next < *capacity || next > SIZE_MAX / sizeof(size_t)) {
    return false;
  }
  size_t *grown = ts_calloc(next, sizeof(*grown));
  if (grown == NULL) {
    return false;
  }
  for (size_t index = 0; index < count; index += 1) {
    size_t slot = key(chart, index) & (next - 1);
    while (grown[slot] != 0) {
      slot = (slot + 1) & (next - 1);
    }
    grown[slot] = index + 1;
  }
  ts_free(*hash);
  *hash = grown;
  *capacity = next;
  return true;
}

static bool dynamic_arithmetic_add_item(
  struct DynamicArithmeticChart *chart,
  size_t vertex,
  size_t origin,
  uint8_t rule,
  uint8_t dot
) {
  if (!dynamic_arithmetic_rehash(
        &chart->hash,
        &chart->hash_capacity,
        chart->item_count,
        dynamic_arithmetic_item_key,
        chart
      )) {
    return false;
  }
  const struct DynamicArithmeticRule *production =
    &dynamic_arithmetic_rules[rule];
  uint8_t symbol = dot < production->length
    ? dynamic_arithmetic_symbol(production, dot)
    : DYNAMIC_ARITHMETIC_SYMBOL_COUNT;
  size_t head = vertex * DYNAMIC_ARITHMETIC_SYMBOL_COUNT + symbol;
  bool waiting = symbol >= DYNAMIC_ARITHMETIC_TOKEN_COUNT &&
    symbol < DYNAMIC_ARITHMETIC_SYMBOL_COUNT;
  struct DynamicArithmeticItem item =
    {vertex, origin, waiting ? chart->heads[head] : SIZE_MAX, rule, dot};
  size_t slot = dynamic_arithmetic_hash_key(vertex, origin, rule, dot) &
    (chart->hash_capacity - 1);
  while (chart->hash[slot] != 0) {
    struct DynamicArithmeticItem existing = chart->items[chart->hash[slot] - 1];
    if (
      existing.vertex == vertex &&
      existing.origin == origin &&
      existing.rule == rule &&
      existing.dot == dot
    ) {
      return true;
    }
    slot = (slot + 1) & (chart->hash_capacity - 1);
  }
  struct DynamicArithmeticItem *items = source_grow(
    chart->items,
    &chart->item_capacity,
    chart->item_count,
    sizeof(*chart->items)
  );
  if (items == NULL) {
    return false;
  }
  chart->items = items;
  size_t *pending = source_grow(
    chart->pending,
    &chart->pending_capacity,
    chart->pending_count,
    sizeof(*chart->pending)
  );
  if (pending == NULL) {
    return false;
  }
  chart->pending = pending;
  chart->items[chart->item_count] = item;
  if (waiting) {
    chart->heads[head] = chart->item_count;
  }
  chart->hash[slot] = ++chart->item_count;
  size_t position = chart->pending_count++;
  while (position > 0) {
    size_t parent = (position - 1) / 2;
    if (
      dynamic_arithmetic_precedes(
        chart,
        chart->pending[parent],
        chart->item_count - 1
      )
    ) {
      break;
    }
    chart->pending[position] = chart->pending[parent];
    position = parent;
  }
  chart->pending[position] = chart->item_count - 1;
  return true;
}

static bool dynamic_arithmetic_complete(
  struct DynamicArithmeticChart *chart,
  struct DynamicArithmeticItem item
) {
  uint8_t symbol = dynamic_arithmetic_rules[item.rule].left;
  size_t head = item.origin * DYNAMIC_ARITHMETIC_SYMBOL_COUNT + symbol;
  if (!dynamic_arithmetic_rehash(
        &chart->completion_hash,
        &chart->completion_hash_capacity,
        chart->completion_count,
        dynamic_arithmetic_completion_key,
        chart
      )) {
    return false;
  }
  size_t slot =
    dynamic_arithmetic_hash_key(item.vertex, item.origin, symbol, 0) &
    (chart->completion_hash_capacity - 1);
  while (chart->completion_hash[slot] != 0) {
    struct DynamicArithmeticCompletion completion =
      chart->completions[chart->completion_hash[slot] - 1];
    if (
      completion.vertex == item.vertex &&
      completion.origin == item.origin &&
      completion.symbol == symbol
    ) {
      return true;
    }
    slot = (slot + 1) & (chart->completion_hash_capacity - 1);
  }
  struct DynamicArithmeticCompletion *completions = source_grow(
    chart->completions,
    &chart->completion_capacity,
    chart->completion_count,
    sizeof(*chart->completions)
  );
  if (completions == NULL) {
    return false;
  }
  chart->completions = completions;
  chart->completions[chart->completion_count] =
    (struct DynamicArithmeticCompletion){
      item.vertex,
      item.origin,
      chart->completed[head],
      symbol
  };
  chart->completed[head] = chart->completion_count;
  chart->completion_hash[slot] = ++chart->completion_count;
  for (size_t index = chart->heads[head]; index != SIZE_MAX;) {
    struct DynamicArithmeticItem parent = chart->items[index];
    index = parent.next;
    if (!dynamic_arithmetic_add_item(
          chart,
          item.vertex,
          parent.origin,
          parent.rule,
          (uint8_t)(parent.dot + 1)
        )) {
      return false;
    }
  }
  return true;
}

static enum ArithmeticValidation
dynamic_arithmetic_parse_graph(const struct DynamicArithmeticGraph *graph) {
  struct DynamicArithmeticChart chart = {.graph = graph};
  enum ArithmeticValidation result = ARITHMETIC_VALIDATION_RESOURCE_FAILURE;
  if (
    graph->vertex_count >
    SIZE_MAX / sizeof(size_t) / DYNAMIC_ARITHMETIC_SYMBOL_COUNT
  ) {
    return result;
  }
  chart.heads = ts_malloc(
    graph->vertex_count * DYNAMIC_ARITHMETIC_SYMBOL_COUNT * sizeof(*chart.heads)
  );
  chart.completed = ts_malloc(
    graph->vertex_count *
    DYNAMIC_ARITHMETIC_SYMBOL_COUNT *
    sizeof(*chart.completed)
  );
  if (chart.heads == NULL || chart.completed == NULL) {
    goto finish;
  }
  for (
    size_t index = 0;
    index < graph->vertex_count * DYNAMIC_ARITHMETIC_SYMBOL_COUNT;
    index += 1
  ) {
    chart.heads[index] = SIZE_MAX;
    chart.completed[index] = SIZE_MAX;
  }
  if (!dynamic_arithmetic_add_item(&chart, 0, 0, 0, 0)) {
    goto finish;
  }
  while (chart.pending_count > 0) {
    struct DynamicArithmeticItem item =
      chart.items[dynamic_arithmetic_next(&chart)];
    const struct DynamicArithmeticRule *rule =
      &dynamic_arithmetic_rules[item.rule];
    bool complete = item.dot == rule->length;
    if (
      complete &&
      rule->left == DYNAMIC_ARITHMETIC_START &&
      item.origin == 0 &&
      graph->vertices[item.vertex].position >= graph->required_end
    ) {
      result = ARITHMETIC_VALIDATION_VALID;
      goto finish;
    }
    uint8_t symbol = complete ? DYNAMIC_ARITHMETIC_SYMBOL_COUNT
                              : dynamic_arithmetic_symbol(rule, item.dot);
    for (
      size_t edge = graph->vertices[item.vertex].edge; edge != SIZE_MAX;
      edge = graph->edges[edge].next
    ) {
      struct DynamicArithmeticEdge transition = graph->edges[edge];
      if (transition.tokens == 0) {
        if (!dynamic_arithmetic_add_item(
              &chart,
              transition.target,
              item.origin,
              item.rule,
              item.dot
            )) {
          goto finish;
        }
      } else if (
        symbol < DYNAMIC_ARITHMETIC_TOKEN_COUNT &&
        (transition.tokens & (1u << symbol)) != 0 &&
        !dynamic_arithmetic_add_item(
          &chart,
          transition.target,
          item.origin,
          item.rule,
          (uint8_t)(item.dot + 1)
        )
      ) {
        goto finish;
      }
    }
    if (complete) {
      if (!dynamic_arithmetic_complete(&chart, item)) {
        goto finish;
      }
    } else if (symbol >= DYNAMIC_ARITHMETIC_TOKEN_COUNT) {
      size_t count =
        sizeof(dynamic_arithmetic_rules) / sizeof(dynamic_arithmetic_rules[0]);
      for (size_t candidate = 0; candidate < count; candidate += 1) {
        if (
          dynamic_arithmetic_rules[candidate].left == symbol &&
          !dynamic_arithmetic_add_item(
            &chart,
            item.vertex,
            item.vertex,
            (uint8_t)candidate,
            0
          )
        ) {
          goto finish;
        }
      }
      size_t head = item.vertex * DYNAMIC_ARITHMETIC_SYMBOL_COUNT + symbol;
      for (size_t completion = chart.completed[head]; completion != SIZE_MAX;) {
        struct DynamicArithmeticCompletion matched =
          chart.completions[completion];
        completion = matched.next;
        if (!dynamic_arithmetic_add_item(
              &chart,
              matched.vertex,
              item.origin,
              item.rule,
              (uint8_t)(item.dot + 1)
            )) {
          goto finish;
        }
      }
    }
  }
  result = ARITHMETIC_VALIDATION_INVALID;
finish:
  ts_free(chart.items);
  ts_free(chart.heads);
  ts_free(chart.hash);
  ts_free(chart.completions);
  ts_free(chart.completion_hash);
  ts_free(chart.completed);
  ts_free(chart.pending);
  return result;
}

static size_t
dynamic_arithmetic_reverse_vertex(size_t vertex, size_t endpoint) {
  return vertex == 0 ? endpoint : vertex == endpoint ? 0 : vertex;
}

static enum ArithmeticValidation
dynamic_arithmetic_reverse_graph(struct DynamicArithmeticGraph *graph) {
  size_t endpoint = graph->vertex_ids[graph->length];
  if (endpoint == SIZE_MAX) {
    return ARITHMETIC_VALIDATION_INVALID;
  }
  struct DynamicArithmeticVertex *vertices =
    ts_malloc(graph->vertex_count * sizeof(*vertices));
  if (vertices == NULL) {
    return ARITHMETIC_VALIDATION_RESOURCE_FAILURE;
  }
  for (size_t index = 0; index < graph->vertex_count; index += 1) {
    size_t reversed = dynamic_arithmetic_reverse_vertex(index, endpoint);
    vertices[reversed] = (struct DynamicArithmeticVertex){
      graph->length - graph->vertices[index].position,
      SIZE_MAX
    };
  }
  for (size_t origin = 0; origin < graph->vertex_count; origin += 1) {
    size_t target = dynamic_arithmetic_reverse_vertex(origin, endpoint);
    for (size_t edge = graph->vertices[origin].edge; edge != SIZE_MAX;) {
      struct DynamicArithmeticEdge transition = graph->edges[edge];
      size_t reversed =
        dynamic_arithmetic_reverse_vertex(transition.target, endpoint);
      graph->edges[edge] = (struct DynamicArithmeticEdge){
        target,
        vertices[reversed].edge,
        transition.tokens
      };
      vertices[reversed].edge = edge;
      edge = transition.next;
    }
  }
  graph->required_end = vertices[endpoint].position;
  ts_free(graph->vertices);
  graph->vertices = vertices;
  graph->vertex_capacity = graph->vertex_count;
  return ARITHMETIC_VALIDATION_VALID;
}

static inline enum ArithmeticValidation
validate_dynamic_arithmetic(const int32_t *source, size_t length) {
  struct DynamicArithmeticGraph graph = {.source = source, .length = length};
  enum ArithmeticValidation result = ARITHMETIC_VALIDATION_RESOURCE_FAILURE;
  if (
    length == SIZE_MAX ||
    length + 1 > SIZE_MAX / sizeof(uint64_t) ||
    length + 1 > SIZE_MAX / sizeof(size_t)
  ) {
    return result;
  }
  graph.vertex_ids = ts_malloc((length + 1) * sizeof(*graph.vertex_ids));
  graph.visited = ts_calloc(length + 1, sizeof(*graph.visited));
  graph.emitted = ts_calloc(length + 1, sizeof(*graph.emitted));
  if (
    graph.vertex_ids == NULL || graph.visited == NULL || graph.emitted == NULL
  ) {
    goto finish;
  }
  for (size_t index = 0; index <= length; index += 1) {
    graph.vertex_ids[index] = SIZE_MAX;
    if (
      index < length &&
      source[index] != -1 &&
      !arithmetic_whitespace(source[index])
    ) {
      graph.required_end = index + 1;
    }
  }
  if (!dynamic_arithmetic_build_graph(&graph)) {
    goto finish;
  }
  if (graph.valid) {
    result = ARITHMETIC_VALIDATION_VALID;
    goto finish;
  }
  result = dynamic_arithmetic_reverse_graph(&graph);
  if (result != ARITHMETIC_VALIDATION_VALID) {
    goto finish;
  }
  result = dynamic_arithmetic_project_graph(&graph);
  if (result == ARITHMETIC_VALIDATION_VALID) {
    result = dynamic_arithmetic_parse_graph(&graph);
  }
finish:
  ts_free(graph.vertices);
  ts_free(graph.edges);
  ts_free(graph.vertex_ids);
  ts_free(graph.visited);
  ts_free(graph.emitted);
  ts_free(graph.endpoints);
  ts_free(graph.pending);
  return result;
}

static enum Token classify_arithmetic_source(
  const struct Scanner *scanner,
  TSLexer *lexer,
  struct ArithmeticScan *scan,
  enum ArithmeticValidation *result
) {
  *result = validate_arithmetic_content(scanner, lexer, scan);

  enum Token symbol = TOKEN_COUNT;
  if (
    scan->has_quote &&
    (*result == ARITHMETIC_VALIDATION_VALID ||
      *result == ARITHMETIC_VALIDATION_INCOMPLETE)
  ) {
    symbol = ARITHMETIC_SOURCE_LEFT_PARENTHESIS;
  } else if (*result == ARITHMETIC_VALIDATION_VALID) {
    enum ArithmeticValidation structured =
      validate_structured_expression(&scan->tokens);
    if (structured == ARITHMETIC_VALIDATION_RESOURCE_FAILURE) {
      *result = structured;
    } else if (structured == ARITHMETIC_VALIDATION_VALID) {
      symbol = ARITHMETIC_LEFT_PARENTHESIS;
    } else if (scan->has_expansion) {
      enum ArithmeticValidation dynamic =
        validate_dynamic_arithmetic(scan->source, scan->source_length);
      if (dynamic == ARITHMETIC_VALIDATION_VALID) {
        symbol = ARITHMETIC_DYNAMIC_LEFT_PARENTHESIS;
      } else if (dynamic == ARITHMETIC_VALIDATION_RESOURCE_FAILURE) {
        *result = dynamic;
      }
    }
  } else if (*result == ARITHMETIC_VALIDATION_INCOMPLETE) {
    symbol = ARITHMETIC_LEFT_PARENTHESIS;
  }

  if (*result == ARITHMETIC_VALIDATION_RESOURCE_FAILURE) {
    lookahead_fail((struct LookaheadLexer *)lexer);
  }
  return symbol;
}

static bool scan_arithmetic_left_parenthesis(
  struct Scanner *scanner,
  TSLexer *lexer,
  const bool *valid_symbols
) {
  lexer->mark_end(lexer);
  lexer->advance(lexer, false);
  struct ArithmeticScan scan = {0};
  enum ArithmeticValidation result;
  enum Token symbol =
    classify_arithmetic_source(scanner, lexer, &scan, &result);
  clear_arithmetic_scan(&scan);
  if (lookahead_is_pending(lexer)) {
    return false;
  }
  if (
    result == ARITHMETIC_VALIDATION_INCOMPLETE &&
    symbol != ARITHMETIC_SOURCE_LEFT_PARENTHESIS
  ) {
    symbol = valid_symbols[ARITHMETIC_LEFT_PARENTHESIS]
      ? ARITHMETIC_LEFT_PARENTHESIS
      : ARITHMETIC_DYNAMIC_LEFT_PARENTHESIS;
  }

  if (symbol == TOKEN_COUNT || !valid_symbols[symbol]) {
    return finish_command_substitution_body_begin(scanner, lexer);
  }

  lexer->result_symbol = (TSSymbol)symbol;
  return true;
}

static bool scan_command_substitution_body_begin(
  struct Scanner *scanner,
  TSLexer *lexer,
  const bool *valid_symbols
) {
  lexer->mark_end(lexer);

  if (
    lexer->lookahead == '(' &&
    (valid_symbols[ARITHMETIC_LEFT_PARENTHESIS] ||
      valid_symbols[ARITHMETIC_DYNAMIC_LEFT_PARENTHESIS] ||
      valid_symbols[ARITHMETIC_SOURCE_LEFT_PARENTHESIS])
  ) {
    return scan_arithmetic_left_parenthesis(scanner, lexer, valid_symbols);
  }

  return finish_command_substitution_body_begin(scanner, lexer);
}

static bool scan_pattern_special_left_bracket(TSLexer *lexer) {
  lexer->advance(lexer, false);
  lexer->mark_end(lexer);
  if (
    lexer->lookahead != ':' &&
    lexer->lookahead != '.' &&
    lexer->lookahead != '='
  ) {
    return false;
  }

  lexer->result_symbol = PATTERN_SPECIAL_LEFT_BRACKET;
  return true;
}

static bool scan_dollar_expansion_start(TSLexer *lexer) {
  lexer->advance(lexer, false);
  if (
    is_parameter_start_character(lexer->lookahead) ||
    lexer->lookahead == '{' ||
    lexer->lookahead == '('
  ) {
    lexer->mark_end(lexer);
    lexer->result_symbol = DOLLAR_EXPANSION_START;
    return true;
  }

  return false;
}

static bool
scan_braced_numeric_parameter_start(TSLexer *lexer, const bool *valid_symbols) {
  bool has_nonzero_digit = false;
  do {
    has_nonzero_digit |= lexer->lookahead != '0';
    lexer->advance(lexer, false);
  } while (is_decimal_digit(lexer->lookahead));
  enum Token symbol = has_nonzero_digit ? BRACED_POSITIONAL_PARAMETER_START
                                        : BRACED_ZERO_PARAMETER_START;
  if (valid_symbols[symbol]) {
    lexer->mark_end(lexer);
    lexer->result_symbol = (TSSymbol)symbol;
    return true;
  }

  return false;
}

static bool
command_element_boundary_symbols_are_valid(const bool *valid_symbols) {
  return (
    valid_symbols[ASSIGNMENT_SEPARATOR_BEGIN] ||
    valid_symbols[REDIRECT_SEPARATOR_BEGIN] ||
    valid_symbols[PIPE_CONTINUATION] ||
    valid_symbols[AND_OR_CONTINUATION] ||
    valid_symbols[TERM_CONTINUATION]
  );
}

static bool element_boundary_symbols_are_valid(const bool *valid_symbols) {
  return valid_symbols[WORD_SEPARATOR_BEGIN] ||
    command_element_boundary_symbols_are_valid(valid_symbols);
}

static bool here_document_end_is_ready(const struct Scanner *scanner) {
  return scanner->active_frame.count > 0 &&
    !scanner->active_frame.at_line_start &&
    scanner->here_document_end_line_consumed;
}

static bool
scan_here_document_end_commit(struct Scanner *scanner, TSLexer *lexer) {
  if (
    !here_document_end_is_ready(scanner) &&
    !(scanner->active_frame.count > 0 &&
      scanner->active_frame.documents[0].ending &&
      logical_source_eof(lookahead_input(lexer)))
  ) {
    return false;
  }
  scanner->here_document_end_line_consumed = false;
  lexer->mark_end(lexer);
  lexer->result_symbol = HERE_DOCUMENT_END_COMMIT;
  finish_active_document(scanner);
  return true;
}

static bool scan_here_document_content_line_start(
  struct Scanner *scanner,
  TSLexer *lexer,
  const bool *valid_symbols
) {
  if (!valid_symbols[HERE_DOCUMENT_CONTENT_LINE_START]) {
    return false;
  }
  lexer->mark_end(lexer);
  scanner->active_frame.at_line_start = false;
  lexer->result_symbol = HERE_DOCUMENT_CONTENT_LINE_START;
  return true;
}

static bool scan_here_document_body_newline(
  const struct Scanner *scanner,
  TSLexer *lexer,
  const bool *valid_symbols
) {
  lexer->mark_end(lexer);
  if (
    finish_term_continuation(scanner, lexer, valid_symbols) !=
    TERM_SOURCE_CONTINUES
  ) {
    return false;
  }
  lexer->result_symbol = SEPARATOR_NEWLINE;
  return true;
}

static bool scan_here_document_sequence_end(
  struct Scanner *scanner,
  TSLexer *lexer,
  const bool *valid_symbols
) {
  if (!scanner->sequence_end_pending) {
    return false;
  }

  scanner->sequence_end_pending = false;
  restore_suspended_documents(scanner);
  lexer->mark_end(lexer);
  finish_term_continuation(scanner, lexer, valid_symbols);
  lexer->result_symbol = HERE_DOCUMENT_SEQUENCE_END;
  return true;
}

void *tree_sitter_sh_external_scanner_create(void) {
  return ts_calloc(1, sizeof(struct Scanner));
}

void tree_sitter_sh_external_scanner_destroy(void *payload) {
  struct Scanner *scanner = payload;
  if (scanner == NULL) {
    return;
  }

  clear_scanner(scanner);
  ts_free(scanner);
}

struct StateWriter {
  char *data;
  size_t length;
  size_t capacity;
};

static bool write_state_bytes(
  struct StateWriter *writer,
  const char *bytes,
  size_t length
) {
  if (length > writer->capacity - writer->length) {
    return false;
  }

  if (length > 0) {
    memcpy(writer->data + writer->length, bytes, length);
  }
  writer->length += length;
  return true;
}

static bool write_state_byte(struct StateWriter *writer, uint8_t byte) {
  char data = (char)byte;
  return write_state_bytes(writer, &data, 1);
}

static bool write_state_size(struct StateWriter *writer, size_t value) {
  return source_write_unsigned(
    (uint8_t *)writer->data,
    writer->capacity,
    &writer->length,
    value
  );
}

static uint8_t document_flags(const struct HereDocument *document) {
  return (uint8_t)((document->quoted ? 1 : 0) |
    (document->strip_tabs ? 2 : 0) |
    (document->ending ? 4 : 0));
}

static bool serialize_document(
  struct StateWriter *writer,
  const struct HereDocument *document,
  bool with_declaration_depth
) {
  return write_state_byte(writer, document_flags(document)) &&
    (!with_declaration_depth ||
      write_state_size(writer, document->declaration_depth)) &&
    write_state_size(writer, document->delimiter_length) &&
    write_state_bytes(
      writer,
      (const char *)document->delimiter,
      document->delimiter_length
    );
}

static bool serialize_document_run(
  struct StateWriter *writer,
  const struct HereDocument *documents,
  size_t count,
  bool with_declaration_depth
) {
  for (size_t index = 0; index < count; index += 1) {
    if (!serialize_document(
          writer,
          &documents[index],
          with_declaration_depth
        )) {
      return false;
    }
  }
  return true;
}

static bool serialize_document_array(
  struct StateWriter *writer,
  const struct HereDocument *documents,
  size_t count,
  bool with_declaration_depth
) {
  return (
    write_state_size(writer, count) &&
    serialize_document_run(writer, documents, count, with_declaration_depth)
  );
}

static bool serialize_scanner_state(
  const struct Scanner *scanner,
  struct StateWriter *writer
) {
  if (
    !write_state_byte(
      writer,
      (scanner->sequence_end_pending ? 1 : 0) |
        (scanner->active_frame.at_line_start ? 2 : 0) |
        (scanner->assignment_tilde_allowed ? 4 : 0)
    ) ||
    !write_state_size(writer, scanner->backquote_depth) ||
    !write_state_size(writer, scanner->substitution_depth) ||
    !write_state_size(writer, scanner->active_frame.body_backquote_depth) ||
    !serialize_document_array(
      writer,
      scanner->pending_documents,
      scanner->pending_count,
      true
    ) ||
    !serialize_document_array(
      writer,
      scanner->active_frame.documents,
      scanner->active_frame.count,
      false
    ) ||
    !write_state_size(writer, scanner->suspended_frame_count)
  ) {
    return false;
  }

  for (
    size_t frame_index = 0; frame_index < scanner->suspended_frame_count;
    frame_index += 1
  ) {
    const struct HereDocumentFrame *frame =
      &scanner->suspended_frames[frame_index];
    if (frame->count > SIZE_MAX >> 1) {
      return false;
    }
    if (
      !write_state_size(
        writer,
        (frame->count << 1) | (frame->at_line_start ? 1 : 0)
      ) ||
      !write_state_size(writer, frame->body_backquote_depth) ||
      !serialize_document_run(writer, frame->documents, frame->count, false)
    ) {
      return false;
    }
  }

  uint8_t source_data[SCANNER_STATE_CAPACITY];
  size_t source_length;
  if (
    !source_snapshot_serialize(
      &scanner->source,
      source_data,
      sizeof(source_data),
      &source_length
    ) ||
    !write_state_size(writer, source_length) ||
    !write_state_bytes(writer, (const char *)source_data, source_length) ||
    !write_state_size(writer, scanner->context_count)
  ) {
    return false;
  }
  size_t context_depth = 0;
  for (size_t index = 0; index < scanner->context_count; index += 1) {
    const struct SourceContext *context = &scanner->contexts[index];
    if (
      context->count == 0 ||
      context->count > SIZE_MAX - context_depth ||
      !write_state_size(writer, context->opener) ||
      !write_state_size(writer, context->stage_count) ||
      !write_state_size(writer, context->count) ||
      (is_bracket_fallback_context(context->opener) &&
        !write_state_size(writer, context->bracket_chains)) ||
      (is_enclosing_context(context->opener) &&
        !write_state_size(writer, context->substitution_depth)) ||
      !write_state_byte(writer, context->local_disabled ? 1 : 0)
    ) {
      return false;
    }
    context_depth += context->count;
  }
  uint8_t emission_flags = (scanner->emission.active ? 1 : 0) |
    (scanner->emission.removed_newline ? 2 : 0) |
    (scanner->emission.ends_assignment_colon ? 4 : 0) |
    (scanner->here_document_end_line_consumed ? 8 : 0) |
    (scanner->emission.tracks_brackets ? 16 : 0) |
    (scanner->emission.change_count > 0 ? 32 : 0);
  if (
    !write_state_byte(writer, emission_flags) ||
    (scanner->emission.active &&
      (!write_state_size(writer, scanner->emission.symbol) ||
        !write_state_size(writer, scanner->emission.remaining) ||
        ((scanner->emission.symbol == DOLLAR_SINGLE_QUOTE_ESCAPE ||
           scanner->emission.symbol == COMMENT_START) &&
          !write_state_size(writer, scanner->emission.prefix_remaining)))) ||
    (scanner->emission.tracks_brackets &&
      !write_state_size(writer, scanner->emission.bracket_chains))
  )
    return false;
  if (scanner->emission.change_count == 0) return true;
  if (!write_state_size(writer, scanner->emission.change_count)) return false;
  size_t previous = scanner->emission.remaining;
  for (size_t index = 0; index < scanner->emission.change_count; index += 1) {
    const struct ContinuationChange *change = &scanner->emission.changes[index];
    if (
      change->remaining > previous ||
      !write_state_size(writer, previous - change->remaining) ||
      !write_state_byte(writer, change->disabled ? 1 : 0)
    )
      return false;
    previous = change->remaining;
  }
  return true;
}

struct ScannerSnapshot {
  char data[SCANNER_STATE_CAPACITY];
  size_t length;
};

static bool scanner_snapshot_take(
  const struct Scanner *scanner,
  struct ScannerSnapshot *snapshot
) {
  struct StateWriter writer = {
    .data = snapshot->data,
    .capacity = sizeof(snapshot->data),
  };
  if (!serialize_scanner_state(scanner, &writer)) {
    return false;
  }
  snapshot->length = writer.length;
  return true;
}

static bool scanner_state_fits(const struct Scanner *scanner) {
  struct ScannerSnapshot snapshot;
  return scanner_snapshot_take(scanner, &snapshot);
}

struct SerializedScannerState {
  const char *data;
  size_t length;
  size_t offset;
};

static bool read_byte(struct SerializedScannerState *state, uint8_t *byte) {
  if (state->offset >= state->length) {
    return false;
  }
  *byte = (uint8_t)state->data[state->offset];
  state->offset += 1;
  return true;
}

static bool read_size(struct SerializedScannerState *state, size_t *value) {
  uint64_t decoded;
  if (
    !source_read_unsigned(
      (const uint8_t *)state->data,
      state->length,
      &state->offset,
      &decoded
    ) ||
    decoded > SIZE_MAX
  ) {
    return false;
  }
  *value = (size_t)decoded;
  return true;
}

static bool deserialize_document(
  struct SerializedScannerState *state,
  struct HereDocument *document,
  bool with_declaration_depth
) {
  uint8_t flags;
  size_t declaration_depth = 0;
  size_t delimiter_length;
  if (
    !read_byte(state, &flags) ||
    (flags & ~UINT8_C(7)) != 0 ||
    (with_declaration_depth && !read_size(state, &declaration_depth)) ||
    !read_size(state, &delimiter_length) ||
    delimiter_length > state->length - state->offset
  ) {
    return false;
  }

  uint8_t *delimiter = NULL;
  if (delimiter_length > 0) {
    delimiter = ts_malloc(delimiter_length);
    if (delimiter == NULL) {
      return false;
    }
    memcpy(delimiter, state->data + state->offset, delimiter_length);
  }
  state->offset += delimiter_length;

  *document = (struct HereDocument){
    .delimiter = delimiter,
    .delimiter_length = delimiter_length,
    .declaration_depth = declaration_depth,
    .quoted = (flags & 1) != 0,
    .strip_tabs = (flags & 2) != 0,
    .ending = (flags & 4) != 0,
  };
  return true;
}

static bool deserialize_document_run(
  struct SerializedScannerState *state,
  struct HereDocument **documents,
  size_t *actual_count,
  size_t count,
  bool with_declaration_depth
) {
  if (
    count > SIZE_MAX / sizeof(struct HereDocument) ||
    count > state->length - state->offset
  ) {
    return false;
  }

  if (count == 0) {
    return true;
  }

  *documents = ts_calloc(count, sizeof(struct HereDocument));
  if (*documents == NULL) {
    return false;
  }

  for (size_t index = 0; index < count; index += 1) {
    if (!deserialize_document(
          state,
          &(*documents)[index],
          with_declaration_depth
        )) {
      return false;
    }
    *actual_count += 1;
  }
  return true;
}

static bool deserialize_document_array(
  struct SerializedScannerState *state,
  struct HereDocument **documents,
  size_t *actual_count,
  bool with_declaration_depth
) {
  size_t count;
  return read_size(state, &count) &&
    deserialize_document_run(
      state,
      documents,
      actual_count,
      count,
      with_declaration_depth
    );
}

static bool deserialize_suspended_frames(
  struct SerializedScannerState *state,
  struct Scanner *scanner
) {
  size_t count;
  if (
    !read_size(state, &count) ||
    count > SIZE_MAX / sizeof(struct HereDocumentFrame) ||
    count > state->length - state->offset
  ) {
    return false;
  }
  if (count > 0) {
    scanner->suspended_frames =
      ts_calloc(count, sizeof(struct HereDocumentFrame));
    if (scanner->suspended_frames == NULL) {
      return false;
    }
  }
  scanner->suspended_frame_count = count;
  for (size_t index = 0; index < count; index += 1) {
    size_t packed_count;
    struct HereDocumentFrame *frame = &scanner->suspended_frames[index];
    if (
      !read_size(state, &packed_count) ||
      !read_size(state, &frame->body_backquote_depth) ||
      !deserialize_document_run(
        state,
        &frame->documents,
        &frame->count,
        packed_count >> 1,
        false
      )
    ) {
      return false;
    }
    frame->at_line_start = (packed_count & 1) != 0;
  }
  return true;
}

static bool deserialize_source(
  struct SerializedScannerState *state,
  struct Scanner *scanner
) {
  size_t source_length;
  if (
    !read_size(state, &source_length) ||
    source_length > state->length - state->offset ||
    !source_snapshot_deserialize(
      &scanner->source,
      (const uint8_t *)state->data + state->offset,
      source_length
    )
  ) {
    return false;
  }
  state->offset += source_length;
  return true;
}

static bool deserialize_source_contexts(
  struct SerializedScannerState *state,
  struct Scanner *scanner
) {
  size_t count;
  if (
    !read_size(state, &count) ||
    count > (state->length - state->offset) / 4 ||
    count > SIZE_MAX / sizeof(*scanner->contexts)
  ) {
    return false;
  }
  if (count > 0) {
    scanner->contexts = ts_calloc(count, sizeof(*scanner->contexts));
    if (scanner->contexts == NULL) {
      return false;
    }
  }
  scanner->context_count = count;
  size_t depth = 0;
  for (size_t index = 0; index < count; index += 1) {
    size_t symbol;
    size_t stage_count;
    size_t repeat;
    size_t chains = 0;
    size_t substitution_depth = 0;
    uint8_t disabled;
    if (
      !read_size(state, &symbol) ||
      symbol >= TOKEN_COUNT ||
      !read_size(state, &stage_count) ||
      stage_count == 0 ||
      stage_count > scanner->source.stage_count ||
      !read_size(state, &repeat) ||
      repeat == 0 ||
      repeat > SIZE_MAX - depth ||
      (is_bracket_fallback_context((enum Token)symbol) &&
        (!read_size(state, &chains) || chains >= BRACKET_CHAINS_LIMIT)) ||
      (is_enclosing_context((enum Token)symbol) &&
        !read_size(state, &substitution_depth)) ||
      !read_byte(state, &disabled) ||
      disabled > 1
    ) {
      return false;
    }
    scanner->contexts[index] = (struct SourceContext){
      .opener = (enum Token)symbol,
      .stage_count = stage_count,
      .count = repeat,
      .substitution_depth = substitution_depth,
      .bracket_chains = (uint32_t)chains,
      .local_disabled = disabled != 0,
    };
    depth += repeat;
  }
  return true;
}

static bool deserialize_emission(
  struct SerializedScannerState *state,
  struct Scanner *scanner
) {
  uint8_t flags;
  if (!read_byte(state, &flags) || flags > 63) {
    return false;
  }
  scanner->emission.active = (flags & 1) != 0;
  scanner->emission.removed_newline = (flags & 2) != 0;
  scanner->emission.ends_assignment_colon = (flags & 4) != 0;
  scanner->here_document_end_line_consumed = (flags & 8) != 0;
  scanner->emission.tracks_brackets = (flags & 16) != 0;
  if (!scanner->emission.active) {
    return !scanner->emission.tracks_brackets && (flags & 32) == 0;
  }
  size_t symbol;
  if (
    !read_size(state, &symbol) ||
    symbol >= TOKEN_COUNT ||
    (symbol != SOURCE_BEGIN &&
      LEXICAL_SOURCES[symbol].kind == LEXICAL_SOURCE_NONE) ||
    !read_size(state, &scanner->emission.remaining) ||
    scanner->emission.remaining == 0
  ) {
    return false;
  }
  scanner->emission.symbol = (enum Token)symbol;
  if (
    (symbol == DOLLAR_SINGLE_QUOTE_ESCAPE || symbol == COMMENT_START) &&
    (!read_size(state, &scanner->emission.prefix_remaining) ||
      scanner->emission.prefix_remaining > scanner->emission.remaining)
  )
    return false;
  size_t chains = 0;
  if (
    scanner->emission.tracks_brackets &&
    (!read_size(state, &chains) || chains >= BRACKET_CHAINS_LIMIT)
  ) {
    return false;
  }
  scanner->emission.bracket_chains = (uint32_t)chains;
  if ((flags & 32) != 0) {
    size_t count;
    if (
      (symbol != HERE_END_BEGIN && symbol != HERE_END_STRIP_BEGIN) ||
      scanner->source.stage_count == 0 ||
      scanner->source.stages[scanner->source.stage_count - 1].kind !=
        SOURCE_REMOVE_CONTINUATIONS ||
      !read_size(state, &count) ||
      count == 0 ||
      count > SCANNER_STATE_CAPACITY / 2
    )
      return false;
    scanner->emission.changes =
      ts_calloc(count, sizeof(*scanner->emission.changes));
    if (scanner->emission.changes == NULL) return false;
    scanner->emission.change_count = count;
    size_t previous = scanner->emission.remaining;
    for (size_t index = 0; index < count; index += 1) {
      size_t distance;
      uint8_t disabled;
      if (
        !read_size(state, &distance) ||
        distance > previous ||
        !read_byte(state, &disabled) ||
        disabled > 1
      )
        return false;
      previous -= distance;
      scanner->emission.changes[index] = (struct ContinuationChange){
        .remaining = previous,
        .disabled = disabled != 0,
      };
    }
  }
  return true;
}

static bool deserialize_scanner_state(
  struct Scanner *scanner,
  const char *data,
  size_t length
) {
  struct SerializedScannerState state = {
    .data = data,
    .length = length,
  };
  uint8_t flags;
  if (
    !read_byte(&state, &flags) ||
    flags > 7 ||
    !read_size(&state, &scanner->backquote_depth) ||
    !read_size(&state, &scanner->substitution_depth) ||
    !read_size(&state, &scanner->active_frame.body_backquote_depth) ||
    !deserialize_document_array(
      &state,
      &scanner->pending_documents,
      &scanner->pending_count,
      true
    ) ||
    !deserialize_document_array(
      &state,
      &scanner->active_frame.documents,
      &scanner->active_frame.count,
      false
    ) ||
    !deserialize_suspended_frames(&state, scanner) ||
    !deserialize_source(&state, scanner) ||
    !deserialize_source_contexts(&state, scanner) ||
    !deserialize_emission(&state, scanner) ||
    state.offset != state.length
  ) {
    return false;
  }
  scanner->sequence_end_pending = (flags & 1) != 0;
  scanner->active_frame.at_line_start = (flags & 2) != 0;
  scanner->assignment_tilde_allowed = (flags & 4) != 0;
  return true;
}

static bool scanner_matches_state(
  const struct Scanner *scanner,
  const char *data,
  size_t length
) {
  struct ScannerSnapshot current;
  return scanner_snapshot_take(scanner, &current) &&
    current.length == length &&
    memcmp(current.data, data, length) == 0;
}

static void restore_scanner_state(
  struct Scanner *scanner,
  const char *data,
  size_t length
) {
  if (scanner_matches_state(scanner, data, length)) {
    return;
  }
  clear_scanner(scanner);
  if (!deserialize_scanner_state(scanner, data, length)) {
    clear_scanner(scanner);
  }
}

static void scanner_snapshot_restore(
  struct Scanner *scanner,
  const struct ScannerSnapshot *snapshot
) {
  restore_scanner_state(scanner, snapshot->data, snapshot->length);
}

unsigned
tree_sitter_sh_external_scanner_serialize(void *payload, char *buffer) {
  const struct Scanner *scanner = payload;
  if (scanner == NULL) {
    return 0;
  }

  struct StateWriter writer = {
    .data = buffer + 1,
    .capacity = SCANNER_STATE_CAPACITY,
  };
  if (!serialize_scanner_state(scanner, &writer)) {
    return 0;
  }

  buffer[0] = SCANNER_SERIALIZATION_VERSION;
  return (unsigned)writer.length + 1;
}

void tree_sitter_sh_external_scanner_deserialize(
  void *payload,
  const char *buffer,
  unsigned length
) {
  struct Scanner *scanner = payload;
  if (scanner == NULL) {
    return;
  }

  if (
    length < 1 ||
    length > TREE_SITTER_SERIALIZATION_BUFFER_SIZE ||
    (uint8_t)buffer[0] != SCANNER_SERIALIZATION_VERSION
  ) {
    clear_scanner(scanner);
    return;
  }
  restore_scanner_state(scanner, buffer + 1, length - 1);
}

static bool
scan_here_document_sequence_begin(TSLexer *lexer, const bool *valid_symbols) {
  struct LookaheadLexer *lookahead = (struct LookaheadLexer *)lexer;
  size_t position = lookahead->position;
  lexer->mark_end(lexer);
  bool crossed_layout = scan_horizontal_blanks(lexer);
  if (
    lexer->lookahead == '#' &&
    (crossed_layout || !word_source_can_continue(valid_symbols))
  ) {
    advance_to_comment_end(lexer);
  }
  if (lexer->lookahead == '\n') {
    lexer->result_symbol = HERE_DOCUMENT_SEQUENCE_BEGIN;
    return true;
  }
  if (lookahead->position != position) {
    lookahead_seek(lookahead, position);
  }
  return false;
}

static bool element_boundary_starts(TSLexer *lexer, const bool *valid) {
  return element_boundary_symbols_are_valid(valid) &&
    (is_horizontal_blank(lexer->lookahead) ||
      is_one_of(lexer->lookahead, ";&|\n#"));
}

static bool shell_boundary_starts(TSLexer *lexer, const bool *valid) {
  int32_t character = lexer->lookahead;
  bool comment_boundary =
    valid[COMMENT_BOUNDARY] || valid[TRAILING_COMMENT_BOUNDARY];
  bool shell_boundary = valid[PATTERN_CONTINUATION] ||
    valid[PATTERN_END] ||
    valid[PIPE_CONTINUATION] ||
    valid[AND_OR_CONTINUATION] ||
    valid[REDIRECT_LIST_BEGIN] ||
    valid[CASE_ITEM_END] ||
    comment_boundary;
  return shell_boundary &&
    (is_horizontal_blank(character) ||
      (character == '|' &&
        (valid[PATTERN_CONTINUATION] ||
          valid[PIPE_CONTINUATION] ||
          valid[AND_OR_CONTINUATION])) ||
      (character == ')' && valid[PATTERN_END]) ||
      (character == ';' && valid[CASE_ITEM_END]) ||
      (character == '#' && comment_boundary) ||
      ((character == '<' || character == '>' || is_decimal_digit(character)) &&
        valid[REDIRECT_LIST_BEGIN]));
}

static bool
scan_dispatch(struct Scanner *scanner, TSLexer *lexer, const bool *valid) {
  if (valid[COMMAND_SUBSTITUTION_BODY_BEGIN]) {
    return scan_command_substitution_body_begin(scanner, lexer, valid);
  }
  if (
    valid[HERE_DOCUMENT_SEQUENCE_END] &&
    scan_here_document_sequence_end(scanner, lexer, valid)
  ) {
    return true;
  }
  if (
    valid[HERE_DOCUMENT_END_COMMIT] &&
    scanner->active_frame.count > 0 &&
    scan_here_document_end_commit(scanner, lexer)
  ) {
    return true;
  }
  if (scanner->active_frame.count > 0 && scanner->active_frame.at_line_start) {
    return scan_here_document_content_line_start(scanner, lexer, valid);
  }
  if (
    (valid[ASSIGNMENT_NAME_TOKEN] || valid[FNAME_TOKEN]) &&
    is_name_start_character(lexer->lookahead)
  ) {
    return scan_name_or_reserved_word(lexer, valid);
  }
  if (
    (is_arithmetic_operator_start(lexer->lookahead) ||
      lexer->lookahead == ')' ||
      arithmetic_whitespace(lexer->lookahead)) &&
    (arithmetic_operator_boundary_is_valid(valid) ||
      valid[ARITHMETIC_CLOSING_BOUNDARY])
  ) {
    return scan_arithmetic_boundary(lexer, valid);
  }
  if (
    scanner->active_frame.count > 0 &&
    lexer->lookahead == '\n' &&
    valid[SEPARATOR_NEWLINE] &&
    !has_startable_pending_document(scanner) &&
    !valid[HERE_END_BEGIN] &&
    !valid[HERE_END_STRIP_BEGIN] &&
    !valid[FUNCTION_BODY_CONTINUATION_BOUNDARY]
  ) {
    return scan_here_document_body_newline(scanner, lexer, valid);
  }
  if (valid[HERE_END_BEGIN] || valid[HERE_END_STRIP_BEGIN]) {
    return scan_here_document_delimiter(
      scanner,
      lexer,
      valid[HERE_END_STRIP_BEGIN]
    );
  }
  if (valid[DOLLAR_SINGLE_QUOTE_ESCAPE] && lexer->lookahead == '\\') {
    return scan_dollar_single_quote_token(lexer);
  }
  if (valid[FUNCTION_BODY_CONTINUATION_BOUNDARY]) {
    lexer->mark_end(lexer);
    lexer->result_symbol = FUNCTION_BODY_CONTINUATION_BOUNDARY;
    return true;
  }
  if (
    valid[HERE_DOCUMENT_SEQUENCE_BEGIN] &&
    has_startable_pending_document(scanner) &&
    scan_here_document_sequence_begin(lexer, valid)
  ) {
    return true;
  }
  if (element_boundary_starts(lexer, valid)) {
    return scan_element_boundary(scanner, lexer, valid);
  }
  if (valid[PRE_NEWLINE_BLANK] && is_horizontal_blank(lexer->lookahead)) {
    scan_horizontal_blanks(lexer);
    lexer->mark_end(lexer);
    return classify_layout_run(lexer, valid);
  }
  if (shell_boundary_starts(lexer, valid)) {
    return scan_shell_boundary(lexer, valid);
  }
  if (lexer->lookahead == '$' && valid[DOLLAR_EXPANSION_START]) {
    return scan_dollar_expansion_start(lexer);
  }
  if (lexer->lookahead == ':' && valid[PATTERN_CHARACTER_CLASS_END_COLON]) {
    return accept_character(lexer, PATTERN_CHARACTER_CLASS_END_COLON) &&
      lexer->lookahead == ']';
  }
  if (lexer->lookahead == '[' && valid[PATTERN_SPECIAL_LEFT_BRACKET]) {
    return scan_pattern_special_left_bracket(lexer);
  }
  if (
    (valid[PATTERN_BRACKET_HYPHEN] || valid[PATTERN_BRACKET_RANGE_OPERATOR]) &&
    lexer->lookahead == '-'
  ) {
    return scan_pattern_bracket_hyphen(lexer, valid);
  }
  const enum Token bracket_characters[] = {
    PARAMETER_PATTERN_BRACKET_CHARACTER,
    PATTERN_BRACKET_CHARACTER,
  };
  for (
    size_t index = 0;
    index < sizeof(bracket_characters) / sizeof(bracket_characters[0]);
    index += 1
  ) {
    if (
      valid[bracket_characters[index]] &&
      scan_pattern_bracket_character(scanner, lexer, bracket_characters[index])
    ) {
      return true;
    }
  }
  if (lexer->lookahead == '{') {
    return valid[LEFT_BRACE] &&
      scan_delimited_character_token(lexer, LEFT_BRACE);
  }
  if (lexer->lookahead == '}') {
    bool reachable = valid[RIGHT_BRACE] &&
      (!valid[TERM_CONTINUATION] ||
        !(valid[WORD_SEPARATOR_BEGIN] ||
          valid[ASSIGNMENT_SEPARATOR_BEGIN] ||
          valid[REDIRECT_SEPARATOR_BEGIN]));
    return (reachable || valid[FNAME_TOKEN]) &&
      scan_delimited_character_token(lexer, RIGHT_BRACE);
  }
  if (
    is_decimal_digit(lexer->lookahead) &&
    (valid[BRACED_ZERO_PARAMETER_START] ||
      valid[BRACED_POSITIONAL_PARAMETER_START])
  ) {
    return scan_braced_numeric_parameter_start(lexer, valid);
  }
  if (is_decimal_digit(lexer->lookahead)) {
    return valid[FILE_DESCRIPTOR] && scan_file_descriptor(lexer);
  }
  if (lexer->lookahead == '!') {
    return (valid[PIPELINE_NEGATION] || valid[FNAME_TOKEN]) &&
      scan_delimited_character_token(lexer, PIPELINE_NEGATION);
  }
  return is_lowercase_letter(lexer->lookahead) &&
    scan_reserved_word(lexer, valid);
}

static void complete_ambiguous_substitutions(struct LookaheadLexer *lookahead) {
  while (!lookahead->failed && lookahead->active != SIZE_MAX) {
    lookahead->requested = SIZE_MAX;
    size_t index = lookahead->active;
    struct AmbiguousSubstitution substitution = lookahead->substitutions[index];
    if (!substitution.scan_complete) {
      if (substitution.scan_started) {
        lookahead_seek(lookahead, substitution.resume);
      } else {
        lookahead_seek(lookahead, substitution.start);
        lookahead->lexer.advance(&lookahead->lexer, false);
        substitution.scan_started = true;
      }
      enum Token symbol = classify_arithmetic_source(
        &substitution.context,
        &lookahead->lexer,
        &substitution.scan,
        &substitution.result
      );
      substitution.resume = lookahead->position;
      if (!lookahead_is_pending(&lookahead->lexer)) {
        substitution.arithmetic = symbol != TOKEN_COUNT;
        substitution.scan_complete = true;
        clear_arithmetic_scan(&substitution.scan);
      }
    }
    if (!lookahead_is_pending(&lookahead->lexer)) {
      if (substitution.arithmetic) {
        if (substitution.result == ARITHMETIC_VALIDATION_VALID) {
          lookahead->lexer.advance(&lookahead->lexer, false);
        }
      } else {
        if (substitution.command == NULL) {
          substitution.command = ts_calloc(1, sizeof(struct EmbeddedSkip));
          substitution.command_resume = substitution.start;
        }
        if (substitution.command == NULL) {
          lookahead_fail(lookahead);
        } else {
          lookahead_seek(lookahead, substitution.command_resume);
          substitution.result = resume_embedded_construct(
            substitution.raw ? NULL : &substitution.context,
            &lookahead->lexer,
            ')',
            false,
            substitution.command
          );
          substitution.command_resume = lookahead->position;
        }
      }
      if (!lookahead_is_pending(&lookahead->lexer)) {
        substitution.end = lookahead->position;
        substitution.complete = true;
        if (substitution.command != NULL) {
          clear_embedded_skip(substitution.command);
          ts_free(substitution.command);
          substitution.command = NULL;
        }
      }
    }
    lookahead->substitutions[index] = substitution;
    lookahead->active =
      substitution.complete ? substitution.parent : lookahead->requested;
  }
  lookahead->requested = SIZE_MAX;
}

static bool lookahead_init(struct LookaheadLexer *lookahead, TSLexer *lexer) {
  *lookahead = (struct LookaheadLexer){0};
  if (lexer->advance != logical_advance) {
    return false;
  }
  *lookahead = (struct LookaheadLexer){
    .lexer = *lexer,
    .source = lexer,
    .requested = SIZE_MAX,
    .active = SIZE_MAX,
  };
  lookahead->lexer.advance = lookahead_advance;
  lookahead->lexer.mark_end = lookahead_mark_end;
  lookahead->lexer.eof = lookahead_eof;
  lookahead->views = ts_calloc(1, sizeof(*lookahead->views));
  if (lookahead->views == NULL) {
    lookahead_fail(lookahead);
    return false;
  }
  lookahead->view_count = 1;
  lookahead->view_capacity = 1;
  lookahead->views[0].input = (struct LogicalLexer *)lexer;
  return true;
}

static void lookahead_clear(struct LookaheadLexer *lookahead) {
  ts_free(lookahead->characters);
  for (size_t index = 0; index < lookahead->substitution_count; index += 1) {
    clear_arithmetic_scan(&lookahead->substitutions[index].scan);
    if (lookahead->substitutions[index].command != NULL) {
      clear_embedded_skip(lookahead->substitutions[index].command);
      ts_free(lookahead->substitutions[index].command);
    }
  }
  ts_free(lookahead->substitutions);
  for (size_t index = 1; index < lookahead->view_count; index += 1) {
    logical_clear(lookahead->views[index].input);
    ts_free(lookahead->views[index].input);
  }
  ts_free(lookahead->views);
  *lookahead = (struct LookaheadLexer){0};
}

static bool capture_delimiter_continuations(
  struct LexicalEmission *emission,
  const struct LookaheadLexer *lookahead
) {
  size_t view = lookahead->characters[lookahead->position].view;
  size_t count = 0;
  for (
    size_t index = view; index != 0; index = lookahead->views[index].parent
  ) {
    if (++count > SCANNER_STATE_CAPACITY / 2) return false;
  }
  if (count == 0) return true;
  struct ContinuationChange *changes = ts_malloc(count * sizeof(*changes));
  if (changes == NULL) return false;
  size_t mark = lookahead->views[0].input->mark;
  size_t end = mark;
  for (size_t index = count; index > 0; index -= 1) {
    const struct LookaheadView *entry = &lookahead->views[view];
    const struct LogicalLexer *input = entry->input;
    if (
      entry->suffix_count != 1 ||
      entry->inherited + 1 != input->cursor.stage_count ||
      input->cursor.initial[entry->inherited].kind !=
        SOURCE_REMOVE_CONTINUATIONS ||
      input->base > end
    ) {
      ts_free(changes);
      return false;
    }
    changes[index - 1] = (struct ContinuationChange){
      .remaining = mark - input->base,
      .disabled = input->cursor.initial[entry->inherited].disabled,
    };
    end = input->base;
    view = entry->parent;
  }
  emission->changes = changes;
  emission->change_count = count;
  return true;
}

static bool scan_with_lookahead(
  struct Scanner *scanner,
  TSLexer *lexer,
  const bool *valid_symbols
) {
  struct LookaheadLexer lookahead;
  if (!lookahead_init(&lookahead, lexer)) {
    return false;
  }
  bool accepted = scan_dispatch(scanner, &lookahead.lexer, valid_symbols);
  lexer->result_symbol = lookahead.lexer.result_symbol;
  accepted = accepted && !lookahead.failed;
  if (
    accepted &&
    (lexer->result_symbol == HERE_END_BEGIN ||
      lexer->result_symbol == HERE_END_STRIP_BEGIN)
  ) {
    accepted = capture_delimiter_continuations(&scanner->emission, &lookahead);
  }
  lookahead_clear(&lookahead);
  return accepted;
}

static bool scanner_source_ready(struct Scanner *scanner) {
  if (scanner->source.stage_count > 0) {
    return true;
  }
  scanner->source.stages = ts_malloc(sizeof(*scanner->source.stages));
  if (scanner->source.stages == NULL) {
    return false;
  }
  scanner->source.stages[0] = source_stage(SOURCE_REMOVE_CONTINUATIONS);
  scanner->source.stage_count = 1;
  return true;
}

static struct SourceStage *
grow_source_stages(struct Scanner *scanner, size_t added) {
  size_t count = scanner->source.stage_count;
  if (count > SIZE_MAX / sizeof(struct SourceStage) - added) {
    return NULL;
  }
  struct SourceStage *stages =
    ts_realloc(scanner->source.stages, (count + added) * sizeof(*stages));
  if (stages == NULL) {
    return NULL;
  }
  scanner->source.stages = stages;
  scanner->source.stage_count += added;
  return stages + count - 1;
}

static bool source_context_push(struct Scanner *scanner, enum Token opener) {
  size_t depth = 0;
  for (size_t index = 0; index < scanner->context_count; index += 1) {
    size_t count = scanner->contexts[index].count;
    if (count == 0 || count >= SIZE_MAX - depth) {
      return false;
    }
    depth += count;
  }
  size_t count = scanner->source.stage_count;
  struct SourceStage *local = &scanner->source.stages[count - 1];
  struct SourceContext *previous = scanner->context_count == 0
    ? NULL
    : &scanner->contexts[scanner->context_count - 1];
  if (
    previous != NULL &&
    previous->opener == opener &&
    previous->stage_count == count &&
    previous->local_disabled == local->disabled
  ) {
    previous->count += 1;
  } else {
    if (scanner->context_count >= SIZE_MAX / sizeof(*scanner->contexts)) {
      return false;
    }
    struct SourceContext *contexts = ts_realloc(
      scanner->contexts,
      (scanner->context_count + 1) * sizeof(*contexts)
    );
    if (contexts == NULL) {
      return false;
    }
    scanner->contexts = contexts;
    contexts[scanner->context_count++] = (struct SourceContext){
      .opener = opener,
      .stage_count = count,
      .count = 1,
      .substitution_depth =
        is_enclosing_context(opener) ? scanner->substitution_depth : 0,
      .local_disabled = local->disabled,
    };
  }
  if (is_backquote_context(opener)) {
    struct SourceStage *stages = grow_source_stages(scanner, 2);
    if (stages == NULL) {
      return false;
    }
    backquote_stages(opener == DOUBLE_QUOTED_BACKQUOTE_START, stages);
    scanner->backquote_depth += 1;
  } else if (is_here_document_context(opener)) {
    if (scanner->active_frame.count == 0) {
      return false;
    }
    struct SourceStage *stages = grow_source_stages(scanner, 3);
    if (stages == NULL) {
      return false;
    }
    here_document_body_stages(&scanner->active_frame.documents[0], stages);
  } else if (opener == SQ_OPEN || opener == DOLLAR_SQ_OPEN) {
    local->disabled = true;
  } else if (
    opener == DQ_OPEN || opener == COMMAND_OPEN || is_arithmetic_context(opener)
  ) {
    local->disabled = false;
  }
  return scanner_state_fits(scanner);
}

static bool source_context_pop(struct Scanner *scanner) {
  if (scanner->context_count == 0) {
    return false;
  }
  struct SourceContext *top = &scanner->contexts[scanner->context_count - 1];
  if (top->count == 0) {
    return false;
  }
  struct SourceContext context = *top;
  if (--top->count == 0) {
    scanner->context_count -= 1;
  }
  scanner->source.stage_count = context.stage_count;
  scanner->source.stages[context.stage_count - 1].disabled =
    context.local_disabled;
  if (is_backquote_context(context.opener)) {
    if (scanner->backquote_depth == 0) {
      return false;
    }
    scanner->backquote_depth -= 1;
  }
  return true;
}

static bool source_context_pop_comment(struct Scanner *scanner) {
  return context_opener(scanner) != COMMENT_START ||
    source_context_pop(scanner);
}

static bool source_context_pop_backquote(struct Scanner *scanner) {
  size_t inner_depth = scanner->backquote_depth;
  size_t context = scanner->context_count;
  while (
    context > 0 && !is_backquote_context(scanner->contexts[context - 1].opener)
  ) {
    context -= 1;
  }
  if (context == 0) {
    return false;
  }
  scanner->substitution_depth =
    scanner->contexts[context - 1].substitution_depth;
  while (scanner->context_count >= context) {
    if (!source_context_pop(scanner)) {
      return false;
    }
  }
  while (
    (scanner->active_frame.count > 0 || scanner->sequence_end_pending) &&
    scanner->active_frame.body_backquote_depth >= inner_depth
  ) {
    scanner->sequence_end_pending = false;
    if (scanner->suspended_frame_count > 0) {
      restore_suspended_documents(scanner);
    } else {
      clear_document_array(
        &scanner->active_frame.documents,
        &scanner->active_frame.count
      );
    }
  }
  discard_enclosed_pending_documents(scanner);
  return true;
}

static bool begin_here_document_end(
  struct Scanner *scanner,
  TSLexer *lexer,
  const struct HereDocumentBoundary *bound,
  const bool *valid
) {
  enum Token symbol = bound->document.quoted ? QUOTED_HERE_DOCUMENT_END_BEGIN
                                             : HERE_DOCUMENT_END_BEGIN;
  if (!valid[symbol]) {
    return false;
  }
  while (scanner->context_count > bound->context + 1) {
    if (!source_context_pop(scanner)) {
      return false;
    }
  }
  while (scanner->suspended_frame_count > bound->frame) {
    restore_suspended_documents(scanner);
  }
  scanner->substitution_depth =
    scanner->contexts[bound->context].substitution_depth;
  scanner->backquote_depth = scanner->active_frame.body_backquote_depth;
  discard_enclosed_pending_documents(scanner);
  scanner->active_frame.documents[0].ending = true;
  scanner->active_frame.at_line_start = false;
  scanner->sequence_end_pending = false;
  lexer->result_symbol = (TSSymbol)symbol;
  return true;
}

static bool source_context_commit(struct Scanner *scanner, enum Token symbol) {
  switch (symbol) {
    case SQ_OPEN:
    case DQ_OPEN:
    case DOLLAR_SQ_OPEN:
    case PARAMETER_OPEN:
    case COMMAND_OPEN:
    case BACKQUOTE_START:
    case DOUBLE_QUOTED_BACKQUOTE_START:
    case WORD_TILDE_START:
    case ASSIGNMENT_TILDE_START:
    case PARAMETER_TILDE_START:
    case WORD_FALLBACK_LITERAL_BEGIN:
    case ASSIGNMENT_FALLBACK_LITERAL_BEGIN:
    case PARAMETER_FALLBACK_LITERAL_BEGIN:
      return source_context_push(scanner, symbol);
    case SQ_CLOSE:
    case DQ_CLOSE:
    case DOLLAR_SQ_CLOSE:
    case PARAMETER_CLOSE:
    case ARITHMETIC_EXPANSION_END:
    case HERE_DOCUMENT_END_COMMIT:
    case WORD_BRACKET_FALLBACK_END:
    case ASSIGNMENT_BRACKET_FALLBACK_END:
    case PARAMETER_BRACKET_FALLBACK_END:
      return source_context_pop(scanner);
    case ARITHMETIC_LEFT_PARENTHESIS:
    case ARITHMETIC_DYNAMIC_LEFT_PARENTHESIS:
    case ARITHMETIC_SOURCE_LEFT_PARENTHESIS:
      return source_context_pop(scanner) &&
        source_context_push(scanner, symbol);
    case COMMENT_BOUNDARY:
    case TRAILING_COMMENT_BOUNDARY:
      return context_opener(scanner) == COMMENT_START ||
        source_context_push(scanner, COMMENT_START);
    case BACKQUOTE_END:
      return source_context_pop_backquote(scanner);
    case COMMAND_SUBSTITUTION_END:
      if (scanner->substitution_depth == 0 || !source_context_pop(scanner)) {
        return false;
      }
      scanner->substitution_depth -= 1;
      discard_enclosed_pending_documents(scanner);
      return true;
    case HERE_DOCUMENT_LINE_END:
    case NEWLINE:
    case COMMENT_LINE_END:
    case LOGICAL_NEWLINE_BEGIN:
      if (!source_context_pop_comment(scanner)) {
        return false;
      }
      if (
        symbol == HERE_DOCUMENT_LINE_END &&
        !activate_startable_pending_documents(scanner)
      ) {
        return false;
      }
      if (scanner->active_frame.count > 0) {
        scanner->active_frame.at_line_start = true;
      }
      return true;
    default:
      return true;
  }
}

static uint32_t bracket_chains_after_token(
  const struct LogicalLexer *input,
  uint32_t chains,
  bool filename
) {
  for (size_t index = 0; index < input->cursor.logical_count; index += 1) {
    const struct SourceCharacter *character = &input->cursor.logical[index];
    if (character->origin.end <= 0) {
      continue;
    }
    if ((size_t)character->origin.end + input->base > input->mark) {
      break;
    }
    chains = filename && character->value == '/'
      ? 0
      : bracket_chains_after_literal(chains, character->value);
  }
  return chains;
}

static size_t dollar_escape_prefix(const struct LogicalLexer *input) {
  if (input->cursor.logical_count < 2) return 0;
  const struct SourceCharacter *chars = input->cursor.logical;
  const int32_t code = chars[1].value;
  const bool octal = code >= '0' && code <= '7';
  if (!octal && code != 'x' && code != 'u' && code != 'U' && code != 'c')
    return 0;
  const size_t end = input->base + (size_t)chars[octal ? 0 : 1].origin.end;
  return end < input->mark ? end : 0;
}

static bool begin_lexical_emission(
  struct Scanner *scanner,
  const struct LogicalLexer *input,
  enum Token symbol,
  const bool *valid,
  bool recovering
) {
  if (input->mark == 0) {
    return false;
  }
  scanner->emission = (struct LexicalEmission){
    .changes = scanner->emission.changes,
    .change_count = scanner->emission.change_count,
    .symbol = symbol,
    .remaining = input->mark,
    .active = true,
  };
  if (symbol == COMMENT_START) scanner->emission.prefix_remaining = 1;
  if (symbol == DOLLAR_SINGLE_QUOTE_ESCAPE)
    scanner->emission.prefix_remaining = dollar_escape_prefix(input);
  enum Token whole = WHOLE_SOURCES[symbol];
  if (whole != 0 && valid[whole]) {
    bool fragmented = false;
    for (size_t index = 0; index < input->cursor.removal_count; index += 1) {
      const struct SourceRemoval *removal = &input->cursor.removals[index];
      if (
        removal->kind == SOURCE_REMOVED_CONTINUATION &&
        removal->slash >= 0 &&
        (size_t)removal->slash + input->base < input->mark
      ) {
        fragmented = true;
        break;
      }
    }
    if (!fragmented || recovering) scanner->emission.symbol = whole;
  }
  symbol = word_initial_source_symbol(symbol);
  if (
    symbol == ASSIGNMENT_LITERAL_BEGIN ||
    symbol == ASSIGNMENT_FALLBACK_LITERAL_BEGIN
  ) {
    for (size_t index = 0; index < input->cursor.logical_count; index += 1) {
      const struct SourceCharacter *character = &input->cursor.logical[index];
      if (
        character->origin.end > 0 &&
        (size_t)character->origin.end + input->base <= input->mark
      ) {
        scanner->emission.ends_assignment_colon = character->value == ':';
      }
    }
  }
  if (symbol == COMMENT_START) {
    scanner->source.stages[scanner->source.stage_count - 1].disabled = true;
  }
  return true;
}

static bool emission_checkpoint(
  struct Scanner *scanner,
  const struct SourceCursor *cursor,
  size_t cut
) {
  struct SourceSnapshot snapshot = {0};
  if (!source_snapshot_at(cursor, cut, &snapshot)) {
    return false;
  }
  source_snapshot_clear(&scanner->source);
  scanner->source = snapshot;
  return true;
}

static bool
removal_has_slash(const struct SourceCursor *cursor, int64_t slash) {
  for (size_t index = 0; index < cursor->removal_count; index += 1) {
    const struct SourceRemoval *removal = &cursor->removals[index];
    if (
      removal->kind == SOURCE_REMOVED_CONTINUATION && removal->slash == slash
    ) {
      return true;
    }
  }
  return false;
}

static bool
removal_has_newline(const struct SourceCursor *cursor, int64_t newline) {
  for (size_t index = 0; index < cursor->removal_count; index += 1) {
    const struct SourceRemoval *removal = &cursor->removals[index];
    if (
      removal->kind == SOURCE_REMOVED_CONTINUATION &&
      removal->origin.character == newline
    ) {
      return true;
    }
  }
  return false;
}

struct EmissionStep {
  enum Token symbol;
  size_t cut;
  bool accepted;
};

static struct EmissionStep emit_whole_source(
  TSLexer *lexer,
  struct SourceCursor *cursor,
  enum Token symbol,
  size_t remaining
) {
  struct EmissionStep step = {.symbol = symbol, .accepted = true};
  while (step.accepted && step.cut < remaining) {
    step.accepted =
      !lexer->eof(lexer) && source_feed(cursor, take_source_character(lexer));
    if (step.accepted) {
      step.cut += 1;
    }
  }
  lexer->mark_end(lexer);
  return step;
}

static struct EmissionStep
emit_removed_newline(TSLexer *lexer, struct SourceCursor *cursor) {
  struct EmissionStep step = {
    .symbol = REMOVED_NEWLINE,
    .cut = 1,
    .accepted = source_feed(cursor, '\n') && removal_has_newline(cursor, 0),
  };
  lexer->advance(lexer, false);
  lexer->mark_end(lexer);
  return step;
}

static struct EmissionStep emit_single_character(
  TSLexer *lexer,
  struct SourceCursor *cursor,
  enum Token symbol
) {
  struct EmissionStep step = {
    .symbol = symbol,
    .cut = 1,
    .accepted =
      !lexer->eof(lexer) && source_feed(cursor, take_source_character(lexer)),
  };
  lexer->mark_end(lexer);
  return step;
}

static struct EmissionStep emit_backslash(
  TSLexer *lexer,
  struct SourceCursor *cursor,
  enum Token symbol,
  size_t remaining,
  bool *removed_newline
) {
  struct EmissionStep step = {
    .symbol = symbol,
    .cut = 1,
    .accepted = source_feed(cursor, '\\'),
  };
  lexer->advance(lexer, false);
  lexer->mark_end(lexer);
  if (step.accepted && remaining > 1 && lexer->lookahead == '\n') {
    step.accepted = source_feed(cursor, '\n');
    lexer->advance(lexer, false);
    if (step.accepted && removal_has_slash(cursor, 0)) {
      step.symbol = LINE_CONTINUATION;
      *removed_newline = true;
    }
  }
  return step;
}

static struct EmissionStep emit_source_run(
  TSLexer *lexer,
  struct SourceCursor *cursor,
  enum Token symbol,
  size_t remaining,
  bool punctuation
) {
  struct EmissionStep step = {.symbol = symbol, .accepted = true};
  do {
    if (
      lexer->eof(lexer) || !source_feed(cursor, take_source_character(lexer))
    ) {
      step.accepted = false;
      break;
    }
    step.cut += 1;
    lexer->mark_end(lexer);
  } while (
    step.cut < remaining &&
    lexer->lookahead != '\\' &&
    lexer->lookahead != '\n' &&
    !punctuation
  );
  return step;
}

static bool
finish_lexical_emission(struct Scanner *scanner, enum Token completed) {
  struct LexicalEmission *emission = &scanner->emission;
  bool punctuation =
    LEXICAL_SOURCES[emission->symbol].kind == LEXICAL_SOURCE_PHYSICAL;
  if (punctuation) {
    scanner->assignment_tilde_allowed = completed == PUNCT_EQUALS;
  } else if (completed != SOURCE_BEGIN) {
    scanner->assignment_tilde_allowed = emission->ends_assignment_colon;
  }
  if (completed == HERE_DOCUMENT_END_LINE_END) {
    scanner->here_document_end_line_consumed = true;
  }
  bool opens_fallback = is_bracket_fallback_context(completed);
  if (emission->tracks_brackets && !opens_fallback) {
    if (!in_bracket_fallback(scanner)) {
      return false;
    }
    scanner->contexts[scanner->context_count - 1].bracket_chains =
      emission->bracket_chains;
  }
  uint32_t chains = emission->bracket_chains;
  ts_free(emission->changes);
  *emission = (struct LexicalEmission){0};
  if (!source_context_commit(scanner, completed)) {
    return false;
  }
  if (opens_fallback) {
    scanner->contexts[scanner->context_count - 1].bracket_chains = chains;
  }
  return true;
}

static bool apply_continuation_changes(struct Scanner *scanner) {
  struct LexicalEmission *emission = &scanner->emission;
  while (emission->change_count > 0) {
    const struct ContinuationChange *change = emission->changes;
    if (change->remaining < emission->remaining) break;
    if (
      change->remaining != emission->remaining ||
      scanner->source.stage_count == 0
    )
      return false;
    struct SourceStage *stage =
      &scanner->source.stages[scanner->source.stage_count - 1];
    if (stage->kind != SOURCE_REMOVE_CONTINUATIONS) return false;
    *stage = source_stage(SOURCE_REMOVE_CONTINUATIONS);
    stage->disabled = change->disabled;
    emission->change_count -= 1;
    memmove(
      emission->changes,
      emission->changes + 1,
      emission->change_count * sizeof(*emission->changes)
    );
  }
  return true;
}

static bool emit_physical_source(
  struct Scanner *scanner,
  TSLexer *lexer,
  const bool *valid
) {
  struct LexicalEmission *emission = &scanner->emission;
  if (
    emission->symbol >= TOKEN_COUNT ||
    (emission->symbol != SOURCE_BEGIN &&
      LEXICAL_SOURCES[emission->symbol].kind == LEXICAL_SOURCE_NONE)
  ) {
    return false;
  }
  const struct LexicalSource *source = &LEXICAL_SOURCES[emission->symbol];
  if (emission->removed_newline) {
    if (lexer->lookahead != '\n' || !valid[REMOVED_NEWLINE]) {
      return false;
    }
  } else if (emission->remaining == 0) {
    return false;
  }

  if (!apply_continuation_changes(scanner)) return false;
  size_t remaining = emission->remaining;
  if (emission->change_count > 0) remaining -= emission->changes[0].remaining;
  struct SourceCursor cursor;
  if (!source_cursor_resume(&cursor, &scanner->source, NULL, NULL)) {
    return false;
  }
  bool punctuation = source->kind == LEXICAL_SOURCE_PHYSICAL;
  enum Token symbol = emission->symbol == SOURCE_BEGIN ? REMOVED_SOURCE
    : punctuation                                      ? source->prefix
                                                       : source->piece;
  if (emission->prefix_remaining && remaining > emission->prefix_remaining)
    remaining = emission->prefix_remaining;
  struct EmissionStep step;
  if (source->kind == LEXICAL_SOURCE_WHOLE) {
    step = emit_whole_source(lexer, &cursor, symbol, remaining);
  } else if (emission->removed_newline) {
    step = emit_removed_newline(lexer, &cursor);
    emission->removed_newline = false;
  } else if (punctuation && emission->remaining == 1) {
    step = emit_single_character(lexer, &cursor, source->piece);
  } else if (lexer->lookahead == '\\') {
    step = emit_backslash(
      lexer,
      &cursor,
      symbol,
      remaining,
      &emission->removed_newline
    );
  } else {
    step = emit_source_run(lexer, &cursor, symbol, remaining, punctuation);
  }
  if (emission->prefix_remaining && step.symbol == source->piece)
    step.symbol = emission->symbol == COMMENT_START ? COMMENT_MARKER
                                                    : ESCAPE_INTRODUCER_PIECE;
  bool accepted = step.accepted &&
    step.cut <= remaining &&
    valid[step.symbol] &&
    emission_checkpoint(scanner, &cursor, step.cut);
  source_cursor_clear(&cursor);
  if (!accepted) {
    return false;
  }
  emission->remaining -= step.cut;
  if (emission->prefix_remaining) emission->prefix_remaining -= step.cut;
  if (!apply_continuation_changes(scanner)) return false;
  lexer->result_symbol = (TSSymbol)step.symbol;
  return emission->remaining > 0 ||
    finish_lexical_emission(
      scanner,
      word_initial_source_symbol(emission->symbol)
    );
}

struct LexicalOperator {
  const char *spelling;
  enum Token symbol;
};

static const struct LexicalOperator LEXICAL_OPERATORS[] = {
  {"&&", AND_IF_BEGIN},
  {"||", OR_IF_BEGIN},
  {";;", DSEMI_BEGIN},
  {";&", SEMI_AND_BEGIN},
  {"<&", LESSAND_BEGIN},
  {">&", GREATAND_BEGIN},
  {">>", DGREAT_BEGIN},
  {"<>", LESSGREAT_BEGIN},
  {">|", CLOBBER_BEGIN},
  {"<<", DLESS_OPERATOR_BEGIN},
  {"<<-", DLESSDASH_OPERATOR_BEGIN},
  {":-", PARAMETER_VALUE_OPERATOR_BEGIN},
  {":=", PARAMETER_VALUE_OPERATOR_BEGIN},
  {":?", PARAMETER_VALUE_OPERATOR_BEGIN},
  {":+", PARAMETER_VALUE_OPERATOR_BEGIN},
  {"=", PARAMETER_VALUE_OPERATOR_BEGIN},
  {"+", PARAMETER_VALUE_OPERATOR_BEGIN},
  {"%%", PARAMETER_PATTERN_OPERATOR_BEGIN},
  {"%", PARAMETER_PATTERN_OPERATOR_BEGIN},
  {"+", ARITHMETIC_UNARY_OPERATOR_BEGIN},
  {"-", ARITHMETIC_UNARY_OPERATOR_BEGIN},
  {"!", ARITHMETIC_UNARY_OPERATOR_BEGIN},
  {"~", ARITHMETIC_UNARY_OPERATOR_BEGIN},
  {"<<=", ARITHMETIC_ASSIGNMENT_OPERATOR_BEGIN},
  {">>=", ARITHMETIC_ASSIGNMENT_OPERATOR_BEGIN},
  {"*=", ARITHMETIC_ASSIGNMENT_OPERATOR_BEGIN},
  {"/=", ARITHMETIC_ASSIGNMENT_OPERATOR_BEGIN},
  {"%=", ARITHMETIC_ASSIGNMENT_OPERATOR_BEGIN},
  {"+=", ARITHMETIC_ASSIGNMENT_OPERATOR_BEGIN},
  {"-=", ARITHMETIC_ASSIGNMENT_OPERATOR_BEGIN},
  {"&=", ARITHMETIC_ASSIGNMENT_OPERATOR_BEGIN},
  {"^=", ARITHMETIC_ASSIGNMENT_OPERATOR_BEGIN},
  {"|=", ARITHMETIC_ASSIGNMENT_OPERATOR_BEGIN},
  {"=", ARITHMETIC_ASSIGNMENT_OPERATOR_BEGIN},
  {"?", ARITHMETIC_QUESTION_OPERATOR_BEGIN},
  {":", ARITHMETIC_COLON_OPERATOR_BEGIN},
  {"||", ARITHMETIC_LOGICAL_OR_OPERATOR_BEGIN},
  {"&&", ARITHMETIC_LOGICAL_AND_OPERATOR_BEGIN},
  {"|", ARITHMETIC_BITWISE_OR_OPERATOR_BEGIN},
  {"^", ARITHMETIC_BITWISE_XOR_OPERATOR_BEGIN},
  {"&", ARITHMETIC_BITWISE_AND_OPERATOR_BEGIN},
  {"==", ARITHMETIC_EQUALITY_OPERATOR_BEGIN},
  {"!=", ARITHMETIC_EQUALITY_OPERATOR_BEGIN},
  {"<=", ARITHMETIC_RELATIONAL_OPERATOR_BEGIN},
  {">=", ARITHMETIC_RELATIONAL_OPERATOR_BEGIN},
  {"<", ARITHMETIC_RELATIONAL_OPERATOR_BEGIN},
  {">", ARITHMETIC_RELATIONAL_OPERATOR_BEGIN},
  {"<<", ARITHMETIC_SHIFT_OPERATOR_BEGIN},
  {">>", ARITHMETIC_SHIFT_OPERATOR_BEGIN},
  {"+", ARITHMETIC_ADDITIVE_OPERATOR_BEGIN},
  {"-", ARITHMETIC_ADDITIVE_OPERATOR_BEGIN},
  {"*", ARITHMETIC_MULTIPLICATIVE_OPERATOR_BEGIN},
  {"/", ARITHMETIC_MULTIPLICATIVE_OPERATOR_BEGIN},
  {"%", ARITHMETIC_MULTIPLICATIVE_OPERATOR_BEGIN},
};

enum {
  LEXICAL_OPERATOR_COUNT = sizeof(LEXICAL_OPERATORS) /
  sizeof(LEXICAL_OPERATORS[0])
};

static bool lexical_operator_start(int32_t character) {
  for (size_t index = 0; index < LEXICAL_OPERATOR_COUNT; index += 1) {
    if (LEXICAL_OPERATORS[index].spelling[0] == character) {
      return true;
    }
  }
  return false;
}

static bool lexical_operator(TSLexer *lexer, const bool *valid) {
  if (!lexical_operator_start(lexer->lookahead)) {
    return false;
  }
  bool candidates[LEXICAL_OPERATOR_COUNT];
  for (size_t index = 0; index < LEXICAL_OPERATOR_COUNT; index += 1) {
    candidates[index] = valid[LEXICAL_OPERATORS[index].symbol];
  }
  enum Token symbol = TOKEN_COUNT;
  for (size_t length = 0;; length += 1) {
    bool matched = false;
    for (size_t index = 0; index < LEXICAL_OPERATOR_COUNT; index += 1) {
      const struct LexicalOperator *candidate = &LEXICAL_OPERATORS[index];
      if (candidates[index]) {
        candidates[index] = candidate->spelling[length] != '\0' &&
          candidate->spelling[length] == lexer->lookahead;
        matched = matched || candidates[index];
      }
    }
    if (!matched || lexer_at_eof(lexer)) {
      break;
    }
    lexer->advance(lexer, false);
    for (size_t index = 0; index < LEXICAL_OPERATOR_COUNT; index += 1) {
      if (
        candidates[index] &&
        LEXICAL_OPERATORS[index].spelling[length + 1] == '\0'
      ) {
        symbol = LEXICAL_OPERATORS[index].symbol;
        lexer->mark_end(lexer);
        break;
      }
    }
  }
  if (symbol == TOKEN_COUNT) {
    return false;
  }
  lexer->result_symbol = (TSSymbol)symbol;
  return true;
}

static bool lexical_name(TSLexer *lexer, enum Token symbol) {
  if (!is_name_start_character(lexer->lookahead)) {
    return false;
  }
  skip_name(lexer);
  if (symbol == NAME_BEGIN && !is_token_delimiter(lexer)) {
    return false;
  }
  lexer->mark_end(lexer);
  lexer->result_symbol = (TSSymbol)symbol;
  return true;
}

static bool lexical_arithmetic_word(TSLexer *lexer, const bool *valid) {
  if (
    valid[ARITHMETIC_SOURCE_FRAGMENT_BEGIN] &&
    (lexer->lookahead == '\'' || lexer->lookahead == '"')
  ) {
    return accept_character(lexer, ARITHMETIC_SOURCE_FRAGMENT_BEGIN);
  }
  if (!is_name_character(lexer->lookahead)) {
    return false;
  }
  enum Token prefix = TOKEN_COUNT;
  int state = DYNAMIC_LEX_START;
  do {
    if (state >= 0) {
      state = dynamic_arithmetic_lex((uint8_t)state, lexer->lookahead);
    }
    lexer->advance(lexer, false);
    if (state == DYNAMIC_LEX_HEX_PREFIX) {
      prefix = BASE_PREFIX_BEGIN;
      lexer->mark_end(lexer);
    }
  } while (is_name_character(lexer->lookahead));
  uint16_t token = state >= 0 ? dynamic_arithmetic_token((uint8_t)state) : 0;
  enum Token symbol = token == (1u << DYNAMIC_ARITHMETIC_NAME)
    ? ARITHMETIC_VARIABLE_BEGIN
    : token == (1u << DYNAMIC_ARITHMETIC_NUMBER)
    ? ARITHMETIC_NUMBER_BEGIN
    : ARITHMETIC_SOURCE_FRAGMENT_BEGIN;
  if (symbol == ARITHMETIC_NUMBER_BEGIN && prefix != TOKEN_COUNT) {
    lexer->result_symbol = (TSSymbol)prefix;
    return valid[prefix];
  }
  if (!valid[symbol]) {
    return false;
  }
  lexer->mark_end(lexer);
  lexer->result_symbol = (TSSymbol)symbol;
  return true;
}

static bool
quoted_escape_character(int32_t character, bool double_quoted, bool parameter) {
  return character == '\\' ||
    character == '$' ||
    character == '`' ||
    (double_quoted && character == '"') ||
    (parameter && character == '}');
}

static bool lexical_escape(TSLexer *lexer, enum Token symbol) {
  if (lexer->lookahead != '\\') {
    return false;
  }
  lexer->advance(lexer, false);
  int32_t character = lexer->lookahead;
  if (lexer_at_input_end(lexer) || character == '\n') {
    return false;
  }
  bool parameter = symbol == DOUBLE_QUOTED_PARAMETER_ESCAPE_BEGIN;
  bool quoted = symbol == DOUBLE_QUOTE_ESCAPE_BEGIN || parameter;
  if (
    symbol != ESCAPED_CHARACTER_BEGIN &&
    !quoted_escape_character(character, quoted, parameter)
  ) {
    return false;
  }
  return accept_character(lexer, symbol);
}

static bool lexical_text(struct LogicalLexer *input, enum Token symbol) {
  TSLexer *lexer = &input->lexer;
  bool consumed = false;
  bool parameter = symbol == DOUBLE_QUOTED_PARAMETER_TEXT_BEGIN;
  bool quoted = symbol == DOUBLE_QUOTE_TEXT_BEGIN || parameter;
  while (!lexer_at_input_end(lexer)) {
    int32_t character = lexer->lookahead;
    if (symbol == SINGLE_QUOTE_CONTENT_BEGIN) {
      if (character == '\'') {
        break;
      }
    } else if (symbol == DOLLAR_SINGLE_QUOTE_TEXT_BEGIN) {
      if (character == '\'' || character == '\\') {
        break;
      }
    } else if (
      symbol == HERE_DOCUMENT_END_TEXT_BEGIN ||
      symbol == QUOTED_HERE_DOCUMENT_TEXT ||
      symbol == QUOTED_HERE_DOCUMENT_END_TEXT
    ) {
      if (character == '\n') {
        break;
      }
    } else {
      if (
        (quoted && character == '"') ||
        character == '`' ||
        (parameter && character == '}') ||
        (symbol == HERE_DOCUMENT_TEXT_BEGIN && character == '\n')
      ) {
        break;
      }
      if (character == '$') {
        int32_t next = logical_peek(input);
        if (is_parameter_start_character(next) || next == '{' || next == '(') {
          break;
        }
      }
      if (
        character == '\\' &&
        quoted_escape_character(logical_peek(input), quoted, parameter)
      ) {
        break;
      }
    }
    lexer->advance(lexer, false);
    lexer->mark_end(lexer);
    consumed = true;
  }
  lexer->result_symbol = (TSSymbol)symbol;
  return consumed;
}

struct LexicalPunctuation {
  int32_t character;
  enum Token symbol;
};

static const struct LexicalPunctuation LEXICAL_PUNCTUATION[] = {
  {'\'', SQ_CLOSE},
  {'\'', DOLLAR_SQ_CLOSE},
  {'"', DQ_CLOSE},
  {'\'', SQ_OPEN},
  {'\'', DOLLAR_SQ_OPEN},
  {'"', DQ_OPEN},
  {'{', PARAMETER_OPEN},
  {'}', PARAMETER_CLOSE},
  {'(', COMMAND_OPEN},
  {'(', PUNCT_LEFT_PARENTHESIS},
  {')', PUNCT_RIGHT_PARENTHESIS},
  {';', PUNCT_SEMICOLON},
  {'&', PUNCT_AMPERSAND},
  {'|', PUNCT_PIPE},
  {'<', PUNCT_LESS},
  {'>', PUNCT_GREATER},
  {'=', PUNCT_EQUALS},
  {']', PUNCT_RIGHT_BRACKET},
  {':', PUNCT_COLON},
  {'.', PUNCT_DOT},
  {'~', WORD_TILDE_START},
  {'~', ASSIGNMENT_TILDE_START},
  {'~', PARAMETER_TILDE_START},
  {'\n', LOGICAL_NEWLINE_BEGIN},
  {SOURCE_BACKQUOTE_BOUNDARY, BACKQUOTE_END},
  {'`', DOUBLE_QUOTED_BACKQUOTE_START},
  {'`', BACKQUOTE_START},
};

static bool lexical_punctuation(TSLexer *lexer, const bool *valid) {
  for (
    size_t index = 0;
    index < sizeof(LEXICAL_PUNCTUATION) / sizeof(LEXICAL_PUNCTUATION[0]);
    index += 1
  ) {
    const struct LexicalPunctuation *punctuation = &LEXICAL_PUNCTUATION[index];
    if (
      lexer->lookahead == punctuation->character && valid[punctuation->symbol]
    ) {
      if (
        punctuation->symbol == BACKQUOTE_END &&
        !logical_backquote_end((struct LogicalLexer *)lexer)
      ) {
        return false;
      }
      lexer->advance(lexer, false);
      if (
        (punctuation->symbol == PUNCT_SEMICOLON &&
          (lexer->lookahead == ';' || lexer->lookahead == '&')) ||
        (punctuation->symbol == PUNCT_AMPERSAND && lexer->lookahead == '&')
      ) {
        return false;
      }
      lexer->mark_end(lexer);
      lexer->result_symbol = (TSSymbol)punctuation->symbol;
      return true;
    }
  }
  if (lexer->lookahead == '$' && valid[DOLLAR_SQ_DOLLAR]) {
    return accept_character(lexer, DOLLAR_SQ_DOLLAR) &&
      lexer->lookahead == '\'';
  }
  return false;
}

static enum Token parameter_hash_symbol(TSLexer *lexer) {
  lexer->advance(lexer, false);
  int32_t character = lexer->lookahead;
  if (is_name_start_character(character)) {
    skip_name(lexer);
  } else if (is_decimal_digit(character)) {
    skip_decimal_digits(lexer);
  } else if (is_special_parameter_character(character)) {
    lexer->advance(lexer, false);
  } else {
    if (character == '+' || character == '=') {
      lexer->advance(lexer, false);
      if (lexer->lookahead == '}') {
        return TOKEN_COUNT;
      }
    }
    return SPECIAL_PARAMETER_HASH_BEGIN;
  }
  return lexer->lookahead == '}' ? PARAMETER_LENGTH_OPERATOR_BEGIN
                                 : SPECIAL_PARAMETER_HASH_BEGIN;
}

static bool lexical_classify(struct LogicalLexer *input, const bool *valid) {
  TSLexer *lexer = &input->lexer;
  if (lexical_operator(lexer, valid)) {
    return true;
  }
  logical_rewind(input);
  if (lexical_punctuation(lexer, valid)) {
    return true;
  }
  logical_rewind(input);
  const enum Token names[] = {NAME_BEGIN, VARIABLE_NAME_BEGIN};
  for (size_t index = 0; index < sizeof(names) / sizeof(names[0]); index += 1) {
    if (valid[names[index]] && lexical_name(lexer, names[index])) {
      return true;
    }
    logical_rewind(input);
  }
  if (valid[NUMBER_DIGITS_BEGIN] && is_name_character(lexer->lookahead)) {
    skip_name(lexer);
    lexer->mark_end(lexer);
    lexer->result_symbol = NUMBER_DIGITS_BEGIN;
    return true;
  }
  if (
    (valid[ARITHMETIC_NUMBER_BEGIN] ||
      valid[ARITHMETIC_VARIABLE_BEGIN] ||
      valid[ARITHMETIC_SOURCE_FRAGMENT_BEGIN]) &&
    lexical_arithmetic_word(lexer, valid)
  ) {
    return true;
  }
  logical_rewind(input);
  const enum Token escapes[] = {
    ESCAPED_CHARACTER_BEGIN,
    DOUBLE_QUOTE_ESCAPE_BEGIN,
    DOUBLE_QUOTED_PARAMETER_ESCAPE_BEGIN,
    HERE_DOCUMENT_ESCAPE_BEGIN
  };
  for (
    size_t index = 0; index < sizeof(escapes) / sizeof(escapes[0]); index += 1
  ) {
    if (valid[escapes[index]] && lexical_escape(lexer, escapes[index])) {
      return true;
    }
    logical_rewind(input);
  }
  if (is_horizontal_blank(lexer->lookahead) && valid[LOGICAL_BLANK_BEGIN]) {
    scan_horizontal_blanks(lexer);
    lexer->mark_end(lexer);
    // Target edits must invalidate this separator.
    scan_separator_target(lexer);
    lexer->result_symbol = LOGICAL_BLANK_BEGIN;
    return true;
  }
  if (
    valid[ARITHMETIC_BLANK_BEGIN] &&
    lexer->lookahead != '\n' &&
    arithmetic_whitespace(lexer->lookahead)
  ) {
    do {
      lexer->advance(lexer, false);
    } while (
      lexer->lookahead != '\n' && arithmetic_whitespace(lexer->lookahead)
    );
    lexer->mark_end(lexer);
    lexer->result_symbol = ARITHMETIC_BLANK_BEGIN;
    return true;
  }
  if (lexer->lookahead == '#' && valid[PARAMETER_LENGTH_OPERATOR_BEGIN]) {
    enum Token symbol = parameter_hash_symbol(lexer);
    logical_rewind(input);
    if (symbol == TOKEN_COUNT) {
      return false;
    }
    if (symbol == PARAMETER_LENGTH_OPERATOR_BEGIN) {
      return accept_character(lexer, PARAMETER_LENGTH_OPERATOR_BEGIN);
    }
  }
  const struct LexicalPunctuation characters[] = {
    {'*', PATTERN_STAR_BEGIN},
    {'?', PATTERN_QUESTION_BEGIN},
    {'!', PATTERN_NEGATION_BEGIN},
    {'^', PATTERN_NEGATION_BEGIN},
    {']', PATTERN_INITIAL_RIGHT_BRACKET_BEGIN},
    {'#', SPECIAL_PARAMETER_HASH_BEGIN},
    {'-', PARAMETER_HYPHEN_BEGIN},
    {'?', PARAMETER_QUESTION_BEGIN},
  };
  for (
    size_t index = 0; index < sizeof(characters) / sizeof(characters[0]);
    index += 1
  ) {
    if (
      valid[characters[index].symbol] &&
      lexer->lookahead == characters[index].character
    ) {
      return accept_character(lexer, characters[index].symbol);
    }
  }
  if (
    valid[SPECIAL_PARAMETER_BEGIN] &&
    is_special_parameter_character(lexer->lookahead)
  ) {
    return accept_character(lexer, SPECIAL_PARAMETER_BEGIN);
  }
  if (
    valid[UNBRACED_POSITIONAL_PARAMETER_BEGIN] &&
    lexer->lookahead >= '1' &&
    lexer->lookahead <= '9'
  ) {
    return accept_character(lexer, UNBRACED_POSITIONAL_PARAMETER_BEGIN);
  }
  const enum Token texts[] = {
    SINGLE_QUOTE_CONTENT_BEGIN,
    DOUBLE_QUOTE_TEXT_BEGIN,
    DOUBLE_QUOTED_PARAMETER_TEXT_BEGIN,
    DOLLAR_SINGLE_QUOTE_TEXT_BEGIN,
    QUOTED_HERE_DOCUMENT_TEXT,
    QUOTED_HERE_DOCUMENT_END_TEXT,
    HERE_DOCUMENT_END_TEXT_BEGIN,
    HERE_DOCUMENT_TEXT_BEGIN
  };
  for (size_t index = 0; index < sizeof(texts) / sizeof(texts[0]); index += 1) {
    if (valid[texts[index]] && lexical_text(input, texts[index])) {
      return true;
    }
  }
  return false;
}

static bool pattern_structured_start(struct LogicalLexer *input) {
  int32_t character = input->lexer.lookahead;
  if (character == '\\') {
    struct LogicalPosition position = logical_position(input);
    input->lexer.advance(&input->lexer, false);
    bool structured = input->lexer.lookahead != SOURCE_BACKQUOTE_BOUNDARY &&
      !logical_source_eof(input);
    logical_restore_position(input, &position);
    return structured;
  }
  if (character != '$') {
    return character == '\'' || character == '"' || character == '`';
  }
  int32_t follower = logical_peek(input);
  return is_parameter_start_character(follower) ||
    follower == '(' ||
    follower == '{' ||
    follower == '\'';
}

static bool is_tilde_context(enum Token opener) {
  return opener == WORD_TILDE_START ||
    opener == ASSIGNMENT_TILDE_START ||
    opener == PARAMETER_TILDE_START;
}

static bool lexical_pattern_probe(
  const struct Scanner *scanner,
  struct LogicalLexer *input,
  enum Token literal_symbol,
  uint32_t *chains,
  bool *complete
) {
  struct LogicalPosition position = logical_position(input);
  bool parameter = literal_symbol == PARAMETER_LITERAL_BEGIN;
  bool assignment = literal_symbol == ASSIGNMENT_LITERAL_BEGIN;
  enum PatternMode mode = parameter ? PATTERN_PARAMETER
    : assignment                    ? PATTERN_ASSIGNMENT
                                    : PATTERN_WORD;
  enum Token context = pattern_context(scanner);
  if (mode == PATTERN_WORD && word_pattern_is_filename(scanner)) {
    mode = PATTERN_FILENAME;
  }
  if (context == ASSIGNMENT_TILDE_START) {
    mode = PATTERN_ASSIGNMENT_TILDE;
  } else if (context == WORD_TILDE_START) {
    mode = PATTERN_WORD_TILDE;
  } else if (context == PARAMETER_TILDE_START) {
    mode = PATTERN_PARAMETER_TILDE;
  }
  struct LookaheadLexer lookahead = {0};
  bool accepted = lookahead_init(&lookahead, &input->lexer) &&
    lookahead_append(&lookahead, 0) &&
    scan_pattern_bracket(scanner, &lookahead.lexer, mode, chains, complete) &&
    !lookahead_is_pending(&lookahead.lexer);
  lookahead_clear(&lookahead);
  logical_restore_position(input, &position);
  return accepted;
}

static bool lexical_pattern_content(
  struct LogicalLexer *input,
  enum Token symbol,
  const bool *valid
) {
  TSLexer *lexer = &input->lexer;
  bool parameter = symbol == PARAMETER_PATTERN_CLASS_CONTENT_BEGIN ||
    symbol == PARAMETER_PATTERN_COLLATING_CHARACTER_BEGIN ||
    symbol == PARAMETER_PATTERN_EQUIVALENCE_CHARACTER_BEGIN;
  bool text = symbol == PATTERN_CLASS_CONTENT_BEGIN ||
    symbol == PARAMETER_PATTERN_CLASS_CONTENT_BEGIN;
  int32_t marker = text ? ':'
    : symbol == PATTERN_COLLATING_CHARACTER_BEGIN ||
      symbol == PARAMETER_PATTERN_COLLATING_CHARACTER_BEGIN
    ? '.'
    : '=';
  enum Token closer = text ? PATTERN_CHARACTER_CLASS_END_COLON
    : marker == '.'        ? PUNCT_DOT
                           : PUNCT_EQUALS;
  bool has_content = valid[closer];
  bool consumed = false;
  while (
    !pattern_boundary(lexer, parameter) && !pattern_structured_start(input)
  ) {
    int32_t character = lexer->lookahead;
    if (
      (has_content && character == marker && logical_peek(input) == ']') ||
      (character == ']' && marker != '.')
    ) {
      break;
    }
    lexer->advance(lexer, false);
    lexer->mark_end(lexer);
    consumed = true;
    has_content = true;
  }
  lexer->result_symbol = (TSSymbol)symbol;
  return consumed;
}

static bool tilde_prefix_is_plain(
  struct LogicalLexer *input,
  bool assignment,
  bool parameter
) {
  struct LogicalPosition position = logical_position(input);
  bool plain = scan_plain_tilde_prefix(&input->lexer, assignment, parameter);
  logical_restore_position(input, &position);
  return plain;
}

static bool lexical_pattern_literal(
  const struct Scanner *scanner,
  struct LogicalLexer *input,
  enum Token symbol,
  const bool *valid
) {
  TSLexer *lexer = &input->lexer;
  bool parameter = symbol == PARAMETER_LITERAL_BEGIN;
  bool assignment = symbol == ASSIGNMENT_LITERAL_BEGIN;
  enum Token fallback_symbol = parameter ? PARAMETER_FALLBACK_LITERAL_BEGIN
    : assignment                         ? ASSIGNMENT_FALLBACK_LITERAL_BEGIN
                                         : WORD_FALLBACK_LITERAL_BEGIN;
  bool tilde = is_tilde_context(pattern_context(scanner));
  bool consumed = false;
  uint32_t chains = fallback_chains(scanner);
  bool enters_fallback = false;
  while (
    !pattern_boundary(lexer, parameter) && !pattern_structured_start(input)
  ) {
    int32_t character = lexer->lookahead;
    if (
      character == '*' ||
      character == '?' ||
      (tilde && (character == '/' || (assignment && character == ':')))
    ) {
      break;
    }
    if (character == '[') {
      uint32_t after = chains;
      bool complete;
      if (
        !lexical_pattern_probe(scanner, input, symbol, &after, &complete) ||
        complete
      ) {
        break;
      }
      enters_fallback = !in_bracket_fallback(scanner) && valid[fallback_symbol];
    }
    chains = !parameter &&
        !assignment &&
        word_pattern_is_filename(scanner) &&
        character == '/'
      ? 0
      : bracket_chains_after_literal(chains, character);
    bool tilde_prefix =
      assignment && character == ':' && logical_peek(input) == '~';
    lexer->advance(lexer, false);
    lexer->mark_end(lexer);
    consumed = true;
    if (tilde_prefix && tilde_prefix_is_plain(input, true, false)) {
      break;
    }
  }
  lexer->result_symbol = (TSSymbol)(enters_fallback ? fallback_symbol : symbol);
  return consumed;
}

static bool lexical_pattern_classify(
  const struct Scanner *scanner,
  struct LogicalLexer *input,
  const bool *valid
) {
  TSLexer *lexer = &input->lexer;
  if (lexer->lookahead == '#' && valid[SPECIAL_PARAMETER_HASH_BEGIN]) {
    return false;
  }
  enum Token context = context_opener(scanner);
  if (is_bracket_fallback_context(context)) {
    enum Token parent = pattern_context(scanner);
    bool boundary =
      pattern_boundary(lexer, context == PARAMETER_FALLBACK_LITERAL_BEGIN) ||
      (context == ASSIGNMENT_FALLBACK_LITERAL_BEGIN &&
        lexer->lookahead == '~' &&
        scanner->assignment_tilde_allowed) ||
      (is_tilde_context(parent) &&
        (lexer->lookahead == '/' ||
          (parent == ASSIGNMENT_TILDE_START && lexer->lookahead == ':')));
    if (boundary) {
      const enum Token ends[] = {
        WORD_BRACKET_FALLBACK_END,
        ASSIGNMENT_BRACKET_FALLBACK_END,
        PARAMETER_BRACKET_FALLBACK_END
      };
      for (
        size_t index = 0; index < sizeof(ends) / sizeof(ends[0]); index += 1
      ) {
        if (valid[ends[index]]) {
          lexer->mark_end(lexer);
          lexer->result_symbol = (TSSymbol)ends[index];
          return true;
        }
      }
      return false;
    }
  }
  const enum Token contents[] = {
    PARAMETER_PATTERN_CLASS_CONTENT_BEGIN,
    PATTERN_CLASS_CONTENT_BEGIN,
    PARAMETER_PATTERN_COLLATING_CHARACTER_BEGIN,
    PATTERN_COLLATING_CHARACTER_BEGIN,
    PARAMETER_PATTERN_EQUIVALENCE_CHARACTER_BEGIN,
    PATTERN_EQUIVALENCE_CHARACTER_BEGIN,
  };
  for (
    size_t index = 0; index < sizeof(contents) / sizeof(contents[0]); index += 1
  ) {
    if (
      valid[contents[index]] &&
      lexical_pattern_content(input, contents[index], valid)
    ) {
      return true;
    }
  }
  if (
    lexer->lookahead == '[' &&
    (valid[WORD_PATTERN_BRACKET_OPEN] || valid[PARAMETER_PATTERN_BRACKET_OPEN])
  ) {
    enum Token literal = valid[PARAMETER_PATTERN_BRACKET_OPEN]
      ? PARAMETER_LITERAL_BEGIN
      : valid[ASSIGNMENT_LITERAL_BEGIN] ? ASSIGNMENT_LITERAL_BEGIN
                                        : LITERAL_BEGIN;
    uint32_t chains = fallback_chains(scanner);
    bool complete;
    if (!lexical_pattern_probe(scanner, input, literal, &chains, &complete)) {
      return false;
    }
    if (complete) {
      return accept_character(
        lexer,
        valid[PARAMETER_PATTERN_BRACKET_OPEN] ? PARAMETER_PATTERN_BRACKET_OPEN
                                              : WORD_PATTERN_BRACKET_OPEN
      );
    }
  }
  enum Token member = valid[PARAMETER_PATTERN_BRACKET_CHARACTER]
    ? PARAMETER_PATTERN_BRACKET_CHARACTER
    : PATTERN_BRACKET_CHARACTER;
  bool parameter = member == PARAMETER_PATTERN_BRACKET_CHARACTER;
  int32_t character = lexer->lookahead;
  if (valid[member]) {
    if (
      pattern_boundary(lexer, parameter) ||
      pattern_structured_start(input) ||
      character == ']' ||
      character == '-' ||
      (is_one_of(character, "!^") && valid[PATTERN_NEGATION_BEGIN])
    ) {
      return false;
    }
    if (character == '[' && valid[PATTERN_SPECIAL_LEFT_BRACKET]) {
      int32_t follower = logical_peek(input);
      if (follower == ':' || follower == '.' || follower == '=') {
        return false;
      }
    }
    return accept_character(lexer, member);
  }
  if (
    character == '~' &&
    (valid[WORD_TILDE_START] ||
      valid[ASSIGNMENT_TILDE_START] ||
      valid[PARAMETER_TILDE_START])
  ) {
    return false;
  }
  const enum Token literals[] = {
    ASSIGNMENT_LITERAL_BEGIN,
    PARAMETER_LITERAL_BEGIN,
    LITERAL_BEGIN,
  };
  for (
    size_t index = 0; index < sizeof(literals) / sizeof(literals[0]); index += 1
  ) {
    if (
      valid[literals[index]] &&
      lexical_pattern_literal(scanner, input, literals[index], valid)
    ) {
      return true;
    }
  }
  return false;
}

static bool classify_word_start(
  struct Scanner *scanner,
  struct LogicalLexer *input,
  const bool *valid
);

static bool scan_tilde_end(
  struct Scanner *scanner,
  struct LogicalLexer *input,
  const bool *valid
) {
  enum Token context = context_opener(scanner);
  if (!is_tilde_context(context)) {
    return false;
  }
  enum Token end =
    context == ASSIGNMENT_TILDE_START ? ASSIGNMENT_TILDE_END : WORD_TILDE_END;
  int32_t character = input->lexer.lookahead;
  if (
    !valid[end] ||
    !(character == '/' ||
      (context == ASSIGNMENT_TILDE_START && character == ':') ||
      pattern_boundary(&input->lexer, context == PARAMETER_TILDE_START))
  ) {
    return false;
  }
  input->lexer.mark_end(&input->lexer);
  input->lexer.result_symbol = (TSSymbol)end;
  return source_context_pop(scanner);
}

static bool classify_logical_source(
  struct Scanner *scanner,
  struct LogicalLexer *input,
  const bool *valid
) {
  if (
    valid[PATTERN_RANGE_END_LEFT_BRACKET_BEGIN] &&
    input->lexer.lookahead == '[' &&
    logical_peek(input) == ':'
  ) {
    return accept_character(
      &input->lexer,
      PATTERN_RANGE_END_LEFT_BRACKET_BEGIN
    );
  }
  if (
    valid[PATTERN_EMPTY_QUOTE_START] && is_one_of(input->lexer.lookahead, "'\"")
  ) {
    int32_t quote = input->lexer.lookahead;
    struct LogicalPosition position = logical_position(input);
    struct LookaheadLexer lookahead = {0};
    bool empty = lookahead_init(&lookahead, &input->lexer) &&
      lookahead_append(&lookahead, 0);
    if (empty) {
      lookahead.lexer.advance(&lookahead.lexer, false);
      empty =
        (quote != '\'' || lookahead_local_policy(&lookahead.lexer, true)) &&
        lookahead.lexer.lookahead == quote;
    }
    lookahead_clear(&lookahead);
    logical_restore_position(input, &position);
    if (empty) {
      input->lexer.mark_end(&input->lexer);
      input->lexer.result_symbol = PATTERN_EMPTY_QUOTE_START;
      return true;
    }
  }
  if (valid[HERE_DOCUMENT_END_LINE_END] && input->lexer.lookahead == '\n') {
    return accept_character(&input->lexer, HERE_DOCUMENT_END_LINE_END);
  }
  if (scan_tilde_end(scanner, input, valid)) {
    return true;
  }
  if (
    valid[CASE_PATTERN_END] &&
    context_opener(scanner) == CASE_PATTERN_START &&
    is_token_delimiter(&input->lexer)
  ) {
    input->lexer.mark_end(&input->lexer);
    input->lexer.result_symbol = CASE_PATTERN_END;
    return source_context_pop(scanner);
  }
  struct ScannerSnapshot snapshot;
  if (!scanner_snapshot_take(scanner, &snapshot)) {
    return false;
  }
  bool control_recognized = scan_with_lookahead(scanner, &input->lexer, valid);
  if (control_recognized) {
    if (
      input->lexer.result_symbol >= TOKEN_COUNT ||
      !valid[input->lexer.result_symbol]
    ) {
      scanner_snapshot_restore(scanner, &snapshot);
      return false;
    }
    return true;
  }
  scanner_snapshot_restore(scanner, &snapshot);
  logical_rewind(input);
  if (valid[CASE_PATTERN_START] && !is_token_delimiter(&input->lexer)) {
    input->lexer.mark_end(&input->lexer);
    input->lexer.result_symbol = CASE_PATTERN_START;
    return source_context_push(scanner, CASE_PATTERN_START);
  }
  logical_rewind(input);
  if (valid[DECLARATION_WORD_START] || valid[FORWARDING_WORD_START]) {
    struct LookaheadLexer lookahead = {0};
    bool declaration = lookahead_init(&lookahead, &input->lexer) &&
      lookahead_append(&lookahead, 0) &&
      scan_declaration_word(scanner, &lookahead.lexer, valid) &&
      !lookahead_is_pending(&lookahead.lexer);
    enum Token symbol = (enum Token)lookahead.lexer.result_symbol;
    lookahead_clear(&lookahead);
    logical_rewind(input);
    if (declaration) {
      input->lexer.mark_end(&input->lexer);
      input->lexer.result_symbol = (TSSymbol)symbol;
      return true;
    }
  }
  if (!(valid[WORD_TILDE_START] && input->lexer.lookahead == '~')) {
    if (classify_word_start(scanner, input, valid)) {
      return true;
    }
    logical_rewind(input);
  }
  if (input->lexer.lookahead == '\n') {
    enum Token symbol =
      valid[HERE_DOCUMENT_LINE_END] && has_startable_pending_document(scanner)
      ? HERE_DOCUMENT_LINE_END
      : valid[COMMENT_LINE_END] ? COMMENT_LINE_END
      : valid[NEWLINE]          ? NEWLINE
                                : TOKEN_COUNT;
    if (symbol != TOKEN_COUNT) {
      return accept_character(&input->lexer, symbol);
    }
  }
  if (valid[COMMENT_START] && input->lexer.lookahead == '#') {
    if (!advance_to_comment_end(&input->lexer)) {
      return false;
    }
    input->lexer.mark_end(&input->lexer);
    input->lexer.result_symbol = COMMENT_START;
    return true;
  }
  bool lexical_valid[TOKEN_COUNT];
  memcpy(lexical_valid, valid, sizeof(lexical_valid));
  lexical_valid[ASSIGNMENT_TILDE_START] =
    valid[ASSIGNMENT_TILDE_START] && scanner->assignment_tilde_allowed;
  if (
    input->lexer.lookahead == '~' &&
    (lexical_valid[WORD_TILDE_START] ||
      lexical_valid[ASSIGNMENT_TILDE_START] ||
      lexical_valid[PARAMETER_TILDE_START]) &&
    !tilde_prefix_is_plain(
      input,
      lexical_valid[ASSIGNMENT_TILDE_START],
      lexical_valid[PARAMETER_TILDE_START]
    )
  ) {
    lexical_valid[WORD_TILDE_START] = false;
    lexical_valid[ASSIGNMENT_TILDE_START] = false;
    lexical_valid[PARAMETER_TILDE_START] = false;
    if (classify_word_start(scanner, input, lexical_valid)) return true;
    logical_rewind(input);
  }
  if (lexical_pattern_classify(scanner, input, lexical_valid)) {
    return true;
  }
  logical_rewind(input);
  return lexical_classify(input, lexical_valid);
}

static bool classify_word_start(
  struct Scanner *scanner,
  struct LogicalLexer *input,
  const bool *valid
) {
  bool word_valid[TOKEN_COUNT] = {false};
  bool available = false;
  for (
    size_t index = 0;
    index < sizeof(WORD_INITIAL_SYMBOLS) / sizeof(WORD_INITIAL_SYMBOLS[0]);
    index += 1
  ) {
    word_valid[WORD_INITIAL_SYMBOLS[index]] =
      valid[WORD_INITIAL_LITERAL_BEGIN + index];
    available = available || valid[WORD_INITIAL_LITERAL_BEGIN + index];
  }
  if (
    !available ||
    is_token_delimiter(&input->lexer) ||
    !is_word_element_start(&input->lexer)
  ) {
    return false;
  }
  if (is_decimal_digit(input->lexer.lookahead)) {
    skip_decimal_digits(&input->lexer);
    if (input->lexer.lookahead == '<' || input->lexer.lookahead == '>') {
      return false;
    }
    logical_rewind(input);
  }
  if (!classify_logical_source(scanner, input, word_valid)) {
    return false;
  }
  for (
    size_t index = 0;
    index < sizeof(WORD_INITIAL_SYMBOLS) / sizeof(WORD_INITIAL_SYMBOLS[0]);
    index += 1
  ) {
    if (input->lexer.result_symbol == WORD_INITIAL_SYMBOLS[index]) {
      input->lexer.result_symbol =
        (TSSymbol)(WORD_INITIAL_LITERAL_BEGIN + index);
      return true;
    }
  }
  return false;
}

static bool recovery_word_context(const struct Scanner *scanner) {
  enum Token opener = context_opener(scanner);
  return opener == PARAMETER_OPEN ||
    opener == DQ_OPEN ||
    opener == SQ_OPEN ||
    opener == DOLLAR_SQ_OPEN;
}

static bool recovery_shell_level(const struct Scanner *scanner) {
  enum Token opener = context_opener(scanner);
  return opener == TOKEN_COUNT ||
    opener == COMMAND_OPEN ||
    is_backquote_context(opener);
}

static bool recovery_parameter_is_quoted(const struct Scanner *scanner) {
  for (size_t index = scanner->context_count; index > 0; index -= 1) {
    enum Token opener = scanner->contexts[index - 1].opener;
    if (opener != PARAMETER_OPEN) {
      return opener == DQ_OPEN ||
        opener == HERE_DOCUMENT_BODY_START ||
        is_arithmetic_context(opener);
    }
  }
  return false;
}

static void
select_recovery_symbols(const struct Scanner *scanner, bool *valid) {
  static const bool base_symbols[TOKEN_COUNT] = {
    [LEFT_BRACE] = true,
    [PIPELINE_NEGATION] = true,
    [IF_KEYWORD] = true,
    [FOR_KEYWORD] = true,
    [IN_KEYWORD] = true,
    [CASE_KEYWORD] = true,
    [WHILE_KEYWORD] = true,
    [UNTIL_KEYWORD] = true,
    [RIGHT_BRACE] = true,
    [THEN_KEYWORD] = true,
    [ELIF_KEYWORD] = true,
    [ELSE_KEYWORD] = true,
    [FI_KEYWORD] = true,
    [DO_KEYWORD] = true,
    [DONE_KEYWORD] = true,
    [ESAC_KEYWORD] = true,
    [BACKQUOTE_END] = true,
    [PUNCT_LEFT_PARENTHESIS] = true,
    [PUNCT_RIGHT_PARENTHESIS] = true,
    [PUNCT_SEMICOLON] = true,
    [PUNCT_AMPERSAND] = true,
    [PUNCT_PIPE] = true,
    [OR_IF_BEGIN] = true,
    [AND_IF_BEGIN] = true,
    [DSEMI_BEGIN] = true,
    [SEMI_AND_BEGIN] = true,
    [LOGICAL_NEWLINE_BEGIN] = true,
    [COMMENT_MARKER] = true,
    [ESCAPE_INTRODUCER_PIECE] = true,
#define LEXICAL_RECOVERY_SYMBOL(begin, piece) [piece] = true,
    SH_LEXICAL_SOURCE_TOKENS(LEXICAL_RECOVERY_SYMBOL)
#undef LEXICAL_RECOVERY_SYMBOL
#define PHYSICAL_RECOVERY_SYMBOL(begin, prefix, character) \
  [prefix] = true, [character] = true,
      SH_PHYSICAL_SOURCE_TOKENS(PHYSICAL_RECOVERY_SYMBOL)
#undef PHYSICAL_RECOVERY_SYMBOL
#define WHOLE_RECOVERY_SYMBOL(begin, whole) [whole] = true,
        SH_WHOLE_SOURCE_TOKENS(WHOLE_RECOVERY_SYMBOL)
#undef WHOLE_RECOVERY_SYMBOL
          [LINE_CONTINUATION] = true,
    [REMOVED_NEWLINE] = true,
    [SOURCE_BEGIN] = true,
    [REMOVED_SOURCE] = true,
    [HERE_DOCUMENT_END_BEGIN] = true,
    [QUOTED_HERE_DOCUMENT_END_BEGIN] = true,
    [WORD_INITIAL_LITERAL_BEGIN] = true,
    [WORD_INITIAL_FALLBACK_LITERAL_BEGIN] = true,
    [WORD_INITIAL_PATTERN_BRACKET_OPEN] = true,
    [WORD_INITIAL_PATTERN_STAR_BEGIN] = true,
    [WORD_INITIAL_PATTERN_QUESTION_BEGIN] = true,
    [WORD_INITIAL_ESCAPED_CHARACTER_BEGIN] = true,
    [WORD_INITIAL_SQ_OPEN] = true,
    [WORD_INITIAL_DQ_OPEN] = true,
    [WORD_INITIAL_DOLLAR_SQ_DOLLAR] = true,
    [WORD_INITIAL_DOLLAR_EXPANSION_START] = true,
    [WORD_INITIAL_BACKQUOTE_START] = true,
    [WORD_TILDE_START] = true,
  };
  memcpy(valid, base_symbols, sizeof(base_symbols));
  bool shell_level = recovery_shell_level(scanner);
  valid[COMMENT_BOUNDARY] = shell_level;
  valid[TRAILING_COMMENT_BOUNDARY] = shell_level;
  bool word_context = recovery_word_context(scanner);
  if (scanner->emission.active || !word_context) {
    return;
  }
  for (size_t index = 0; index < TOKEN_COUNT; index += 1) {
    if (LEXICAL_SOURCES[index].kind != LEXICAL_SOURCE_NONE) {
      valid[index] = false;
    }
  }
  enum Token opener = context_opener(scanner);
  if (opener == SQ_OPEN) {
    valid[SQ_CLOSE] = true;
    valid[SINGLE_QUOTE_CONTENT_BEGIN] = true;
    return;
  }
  if (opener == DOLLAR_SQ_OPEN) {
    valid[DOLLAR_SQ_CLOSE] = true;
    valid[DOLLAR_SINGLE_QUOTE_TEXT_BEGIN] = true;
    valid[DOLLAR_SINGLE_QUOTE_ESCAPE] = true;
    return;
  }
  bool quoted = opener == DQ_OPEN || recovery_parameter_is_quoted(scanner);
  valid[DOLLAR_EXPANSION_START] = true;
  valid[DOUBLE_QUOTED_BACKQUOTE_START] = quoted;
  valid[BACKQUOTE_START] = !quoted;
  if (opener == DQ_OPEN) {
    valid[DQ_CLOSE] = true;
    valid[DOUBLE_QUOTE_TEXT_BEGIN] = true;
    valid[DOUBLE_QUOTE_ESCAPE_BEGIN] = true;
    return;
  }
  valid[PARAMETER_CLOSE] = true;
  valid[VARIABLE_NAME_BEGIN] = true;
  valid[SPECIAL_PARAMETER_BEGIN] = true;
  valid[SPECIAL_PARAMETER_HASH_BEGIN] = true;
  valid[PARAMETER_LENGTH_OPERATOR_BEGIN] = true;
  valid[PARAMETER_VALUE_OPERATOR_BEGIN] = true;
  valid[PARAMETER_PATTERN_OPERATOR_BEGIN] = true;
  valid[DOUBLE_QUOTED_PARAMETER_TEXT_BEGIN] = quoted;
  valid[DOUBLE_QUOTED_PARAMETER_ESCAPE_BEGIN] = quoted;
  valid[PARAMETER_LITERAL_BEGIN] = !quoted;
  valid[ESCAPED_CHARACTER_BEGIN] = !quoted;
  valid[SQ_OPEN] = !quoted;
  valid[DOLLAR_SQ_DOLLAR] = !quoted;
  valid[DQ_OPEN] = true;
}

static bool classify_recovery_source(
  struct Scanner *scanner,
  struct LogicalLexer *input,
  const bool *valid
) {
  if (recovery_word_context(scanner)) {
    return classify_logical_source(scanner, input, valid);
  }
  if (valid[COMMENT_BOUNDARY] || valid[TRAILING_COMMENT_BOUNDARY]) {
    scan_horizontal_blanks(&input->lexer);
    if (input->lexer.lookahead == '#') {
      return classify_comment_boundary(&input->lexer, valid);
    }
    logical_rewind(input);
  }
  if (
    input->lexer.lookahead == '\n' && !has_startable_pending_document(scanner)
  ) {
    input->lexer.mark_end(&input->lexer);
    struct LookaheadLexer lookahead;
    enum TermContinuation continuation =
      lookahead_init(&lookahead, &input->lexer)
      ? finish_term_continuation(scanner, &lookahead.lexer, valid)
      : TERM_SOURCE_FAILURE;
    if (lookahead.failed) {
      continuation = TERM_SOURCE_FAILURE;
    }
    lookahead_clear(&lookahead);
    if (continuation == TERM_SOURCE_END || continuation == TERM_SOURCE_CLOSES) {
      return false;
    }
    logical_rewind(input);
  }
  const struct LexicalPunctuation reserved_punctuation[] = {
    {'{', LEFT_BRACE},
    {'}', RIGHT_BRACE},
    {'!', PIPELINE_NEGATION},
  };
  for (
    size_t index = 0;
    index < sizeof(reserved_punctuation) / sizeof(reserved_punctuation[0]);
    index += 1
  ) {
    const struct LexicalPunctuation *entry = &reserved_punctuation[index];
    if (input->lexer.lookahead == entry->character && valid[entry->symbol]) {
      if (scan_delimited_character_token(&input->lexer, entry->symbol)) {
        return true;
      }
      logical_rewind(input);
      break;
    }
  }
  if (
    is_lowercase_letter(input->lexer.lookahead) &&
    scan_reserved_word(&input->lexer, valid)
  ) {
    return true;
  }
  logical_rewind(input);
  if (lexical_classify(input, valid)) {
    return true;
  }
  logical_rewind(input);
  return classify_word_start(scanner, input, valid);
}

static bool track_bracket_fallback(
  struct Scanner *scanner,
  struct LogicalLexer *input,
  enum Token symbol,
  const bool *valid
) {
  struct LexicalEmission *emission = &scanner->emission;
  if (is_bracket_fallback_context(word_initial_source_symbol(symbol))) {
    emission->bracket_chains = bracket_chains_after_token(
      input,
      0,
      fallback_is_filename(scanner, word_initial_source_symbol(symbol))
    );
    emission->tracks_brackets = true;
    return true;
  }
  if (!in_bracket_fallback(scanner)) {
    return true;
  }
  enum Token opener = context_opener(scanner);
  enum Token literal = opener == PARAMETER_FALLBACK_LITERAL_BEGIN
    ? PARAMETER_LITERAL_BEGIN
    : opener == ASSIGNMENT_FALLBACK_LITERAL_BEGIN ? ASSIGNMENT_LITERAL_BEGIN
                                                  : LITERAL_BEGIN;
  if (!valid[literal]) {
    return true;
  }
  uint32_t chains = fallback_chains(scanner);
  switch (symbol) {
    case LITERAL_BEGIN:
    case ASSIGNMENT_LITERAL_BEGIN:
    case PARAMETER_LITERAL_BEGIN:
      chains = bracket_chains_after_token(
        input,
        chains,
        fallback_is_filename(scanner, opener)
      );
      break;
    case PATTERN_STAR_BEGIN:
    case PATTERN_QUESTION_BEGIN:
    case DOLLAR_EXPANSION_START:
    case BACKQUOTE_START:
      chains = bracket_chains_after(chains, BRACKET_INPUT_MEMBER);
      break;
    case ESCAPED_CHARACTER_BEGIN:
    case SQ_OPEN:
    case DQ_OPEN:
    case DOLLAR_SQ_DOLLAR: {
      struct LogicalPosition position = logical_position(input);
      logical_rewind(input);
      struct LookaheadLexer lookahead = {0};
      bool ready = lookahead_init(&lookahead, &input->lexer) &&
        lookahead_append(&lookahead, 0);
      enum BracketAtom atom = ready ? skip_bracket_quoted_atom(
                                        scanner,
                                        &lookahead.lexer,
                                        fallback_is_filename(scanner, opener)
                                      )
                                    : BRACKET_ATOM_END;
      lookahead_clear(&lookahead);
      logical_restore_position(input, &position);
      if (!ready) return false;
      if (atom == BRACKET_ATOM_END) chains = 0;
      else if (atom != BRACKET_ATOM_EMPTY)
        chains = bracket_chains_after(chains, BRACKET_INPUT_MEMBER);
      break;
    }
    case WORD_PATTERN_BRACKET_OPEN:
    case PARAMETER_PATTERN_BRACKET_OPEN: {
      struct LogicalPosition position = logical_position(input);
      logical_rewind(input);
      bool complete;
      bool scanned =
        lexical_pattern_probe(scanner, input, literal, &chains, &complete);
      logical_restore_position(input, &position);
      if (!scanned || !complete) {
        return false;
      }
      break;
    }
    default:
      return true;
  }
  emission->bracket_chains = chains;
  emission->tracks_brackets = true;
  return true;
}

static bool here_document_boundary_token_pending(
  const struct Scanner *scanner,
  const bool *valid
) {
  if (scanner->sequence_end_pending && valid[HERE_DOCUMENT_SEQUENCE_END]) {
    return true;
  }
  if (scanner->active_frame.count == 0) {
    return false;
  }
  if (valid[HERE_DOCUMENT_END_COMMIT] && here_document_end_is_ready(scanner)) {
    return true;
  }
  return scanner->active_frame.at_line_start &&
    (valid[HERE_DOCUMENT_END_BEGIN] ||
      valid[QUOTED_HERE_DOCUMENT_END_BEGIN] ||
      valid[HERE_DOCUMENT_CONTENT_LINE_START]);
}

static bool scan_source(
  struct Scanner *scanner,
  TSLexer *lexer,
  const bool *valid,
  bool recovering
) {
  if (!scanner_source_ready(scanner)) {
    return false;
  }
  if (scanner->emission.active) {
    return emit_physical_source(scanner, lexer, valid);
  }
  lexer->mark_end(lexer);
  const enum Token ends[] = {
    COMMAND_SUBSTITUTION_END,
    ARITHMETIC_EXPANSION_END,
  };
  for (size_t index = 0; index < sizeof(ends) / sizeof(ends[0]); index += 1) {
    if (valid[ends[index]]) {
      lexer->result_symbol = (TSSymbol)ends[index];
      return source_context_commit(scanner, ends[index]);
    }
  }
  if (scanner->active_frame.count > 0) {
    enum Token body = scanner->active_frame.documents[0].quoted
      ? QUOTED_HERE_DOCUMENT_BODY_START
      : HERE_DOCUMENT_BODY_START;
    if (valid[body]) {
      scanner->active_frame.at_line_start = true;
      lexer->result_symbol = (TSSymbol)body;
      return source_context_push(scanner, body);
    }
  }
  struct NativeInput native = {.lexer = lexer};
  struct HereDocumentInput documents;
  if (!here_document_input_init(&documents, &native, scanner)) {
    native_input_clear(&native);
    return false;
  }
  if (documents.count > 0) {
    native.boundary = here_document_input_read;
    native.boundary_payload = &documents;
  }
  struct LogicalLexer input;
  if (!logical_init(&input, &native, &scanner->source)) {
    here_document_input_clear(&documents);
    native_input_clear(&native);
    return false;
  }
  size_t leading = logical_raw_position(&input);
  bool accepted = false;
  if (
    leading == 0 &&
    (logical_source_eof(&input) ||
      input.lexer.lookahead == SOURCE_BACKQUOTE_BOUNDARY) &&
    valid[HERE_DOCUMENT_EOF] &&
    scanner->active_frame.count > 0 &&
    is_here_document_context(context_opener(scanner))
  ) {
    lexer->result_symbol = HERE_DOCUMENT_EOF;
    accepted = source_context_pop(scanner);
    if (accepted) finish_active_document(scanner);
  } else if (documents.end != NULL && documents.end->end == 0) {
    accepted = begin_here_document_end(scanner, lexer, documents.end, valid);
  } else if (
    leading > 0 &&
    valid[SOURCE_BEGIN] &&
    !here_document_boundary_token_pending(scanner, valid)
  ) {
    scanner->emission = (struct LexicalEmission){
      .symbol = SOURCE_BEGIN,
      .remaining = leading,
      .active = true,
    };
    lexer->result_symbol = SOURCE_BEGIN;
    accepted = true;
  } else if (
    recovering ? classify_recovery_source(scanner, &input, valid)
               : classify_logical_source(scanner, &input, valid)
  ) {
    enum Token symbol = (enum Token)input.lexer.result_symbol;
    lexer->result_symbol = (TSSymbol)symbol;
    if (
      symbol < TOKEN_COUNT &&
      LEXICAL_SOURCES[symbol].kind != LEXICAL_SOURCE_NONE
    ) {
      accepted =
        begin_lexical_emission(scanner, &input, symbol, valid, recovering) &&
        track_bracket_fallback(scanner, &input, symbol, valid);
    } else {
      accepted = source_context_commit(scanner, symbol);
    }
  }
  accepted = accepted && !native.failed && !input.cursor.failed;
  logical_clear(&input);
  here_document_input_clear(&documents);
  native_input_clear(&native);
  return accepted;
}

bool tree_sitter_sh_external_scanner_scan(
  void *payload,
  TSLexer *lexer,
  const bool *valid_symbols
) {
  if (payload == NULL || (lexer->lookahead == 0 && !lexer->eof(lexer))) {
    return false;
  }
  bool recovering = true;
  for (size_t index = 0; index < TOKEN_COUNT; index += 1) {
    if (!valid_symbols[index]) {
      recovering = false;
      break;
    }
  }
  bool contextual_symbols[TOKEN_COUNT];
  if (recovering) {
    select_recovery_symbols(payload, contextual_symbols);
    valid_symbols = contextual_symbols;
  }
  struct Scanner *scanner = payload;
  struct ScannerSnapshot snapshot;
  if (!scanner_snapshot_take(scanner, &snapshot)) {
    return false;
  }
  if (
    !scan_source(scanner, lexer, valid_symbols, recovering) ||
    lexer->result_symbol >= TOKEN_COUNT ||
    !valid_symbols[lexer->result_symbol] ||
    !scanner_state_fits(scanner)
  ) {
    scanner_snapshot_restore(scanner, &snapshot);
    return false;
  }
  return true;
}
