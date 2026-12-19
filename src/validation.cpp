#include "validation.hpp"
#include "block_types.hpp"
#include "pandoc_convert_util.hpp"
#include "register_helper.hpp"
#include "duckdb/common/types/value.hpp"

#include <set>
#include <map>

namespace duckdb {

// Helper to get a string field from an element struct
static string GetElementStringField(const Value &element, idx_t field_idx) {
	auto &children = StructValue::GetChildren(element);
	if (children[field_idx].IsNull()) {
		return "";
	}
	return children[field_idx].GetValue<string>();
}

// Helper to get an int field from an element struct
static int32_t GetElementIntField(const Value &element, idx_t field_idx, int32_t default_val = 0) {
	auto &children = StructValue::GetChildren(element);
	if (children[field_idx].IsNull()) {
		return default_val;
	}
	return children[field_idx].GetValue<int32_t>();
}

// Helper to get attribute value from an element
static string GetElementAttribute(const Value &element, const string &key) {
	auto &children = StructValue::GetChildren(element);
	auto &attrs = children[BlockTypes::ATTRIBUTES_IDX];
	if (attrs.IsNull()) {
		return "";
	}

	auto &map_entries = MapValue::GetChildren(attrs);
	for (auto &entry : map_entries) {
		if (entry.IsNull()) {
			continue;
		}
		auto &kv = StructValue::GetChildren(entry);
		if (kv.size() >= 2 && !kv[0].IsNull() && kv[0].GetValue<string>() == key) {
			if (!kv[1].IsNull()) {
				return kv[1].GetValue<string>();
			}
		}
	}
	return "";
}

// Valid encodings
// Built from BlockTypes::AllEncodingNames() rather than restated -- a second copy
// of this list is what made `toml` a five-file change with four unchecked copies.
static bool IsValidEncoding(const string &e) {
	for (auto &n : BlockTypes::AllEncodingNames()) {
		if (n == e) {
			return true;
		}
	}
	return false;
}

// Valid kinds
// Built from the vocabulary, not written out. kind='value' was added without
// updating a hardcoded pair here, and every document carrying metadata then
// validated as invalid -- validation is where this extension owns the spec, so
// it must not hold a second, private copy of what the spec says.
static const std::set<string> VALID_KINDS = {BlockTypes::KIND_BLOCK, BlockTypes::KIND_INLINE, BlockTypes::KIND_VALUE};

void ValidationFunctions::DbBlocksValidateFun(DataChunk &args, ExpressionState &state, Vector &result) {
	auto &blocks_vec = args.data[0];

	// Define error struct type
	child_list_t<LogicalType> error_struct_children;
	error_struct_children.push_back(make_pair("element_order", LogicalType::INTEGER));
	error_struct_children.push_back(make_pair("field", LogicalType::VARCHAR));
	error_struct_children.push_back(make_pair("message", LogicalType::VARCHAR));
	auto error_struct_type = LogicalType::STRUCT(std::move(error_struct_children));
	auto error_list_type = LogicalType::LIST(error_struct_type);

	// Define result struct type
	child_list_t<LogicalType> result_struct_children;
	result_struct_children.push_back(make_pair("valid", LogicalType::BOOLEAN));
	result_struct_children.push_back(make_pair("errors", error_list_type));

	auto count = args.size();

	for (idx_t i = 0; i < count; i++) {
		auto blocks_val = blocks_vec.GetValue(i);

		// Handle NULL input
		if (blocks_val.IsNull()) {
			child_list_t<Value> result_values;
			result_values.push_back(make_pair("valid", Value(true)));
			result_values.push_back(make_pair("errors", Value::LIST(error_struct_type, vector<Value>())));
			result.SetValue(i, Value::STRUCT(std::move(result_values)));
			continue;
		}

		auto &blocks_list = ListValue::GetChildren(blocks_val);
		vector<Value> errors;
		std::set<int32_t> seen_orders;
		// Depth of the previous element, for the descend-by-one rule below.
		// Level 0 is a real level (the document root), so "no previous element" needs its
		// own flag: prev_level == 0 would also read as that.
		int32_t prev_level = 0;
		bool has_prev_level = false;

		for (auto &block : blocks_list) {
			if (block.IsNull()) {
				continue;
			}

			auto element_order = GetElementIntField(block, BlockTypes::ELEMENT_ORDER_IDX, -1);
			auto kind = GetElementStringField(block, BlockTypes::KIND_IDX);
			auto element_type = GetElementStringField(block, BlockTypes::ELEMENT_TYPE_IDX);
			auto encoding = GetElementStringField(block, BlockTypes::ENCODING_IDX);

			// LEVEL. `level` and adjacency together describe the entire document tree,
			// so a malformed level does not degrade the structure -- it destroys it.
			// Nothing checked this until 2026-08-31, which is precisely why a
			// NULL-at-top-level convention could be introduced here and propagate to
			// four extensions without anything objecting. NULL, 0, -5 and a 1 -> 3 jump
			// with no parent all returned valid:true.
			{
				auto &lvl_children = StructValue::GetChildren(block);
				const bool level_null =
				    BlockTypes::LEVEL_IDX >= lvl_children.size() || lvl_children[BlockTypes::LEVEL_IDX].IsNull();
				if (level_null) {
					child_list_t<Value> error_values;
					error_values.push_back(make_pair("element_order", Value(element_order)));
					error_values.push_back(make_pair("field", Value("level")));
					error_values.push_back(make_pair(
					    "message", Value("level is NULL; every element carries an explicit structural depth")));
					errors.push_back(Value::STRUCT(std::move(error_values)));
				} else {
					const int32_t lvl = lvl_children[BlockTypes::LEVEL_IDX].GetValue<int32_t>();
					// Level 0 is the explicit document root, and nothing else may sit there.
					// SEVERAL are permitted in one relation: a list can carry many documents --
					// that is what the filename provenance field is for -- and each root opens
					// the next, so a level-0 `document` row is legal wherever it appears. What
					// stays illegal at 0 is every OTHER row: `metadata` at 0 is a top-level
					// blob, not a document. Teague's ruling, 2026-09-16; the 1-based top was
					// chosen to leave 0 free for exactly this.
					const bool is_document_root =
					    lvl == 0 && kind == BlockTypes::KIND_BLOCK && element_type == BlockTypes::TYPE_DOCUMENT;
					if (lvl < 0 || (lvl == 0 && !is_document_root)) {
						child_list_t<Value> error_values;
						error_values.push_back(make_pair("element_order", Value(element_order)));
						error_values.push_back(make_pair("field", Value("level")));
						error_values.push_back(
						    make_pair("message", Value("level " + std::to_string(lvl) +
						                               " is below 1; top level is 1, and level 0 is only the document "
						                               "root: a kind='block' element_type='document' element")));
						errors.push_back(Value::STRUCT(std::move(error_values)));
					} else if (has_prev_level && lvl > prev_level + 1) {
						// Depth-first ordering descends one level at a time. A jump means
						// the parent this element claims is not in the list, so the tree
						// cannot be reconstructed from level and adjacency.
						child_list_t<Value> error_values;
						error_values.push_back(make_pair("element_order", Value(element_order)));
						error_values.push_back(make_pair("field", Value("level")));
						error_values.push_back(
						    make_pair("message", Value("level jumps from " + std::to_string(prev_level) + " to " +
						                               std::to_string(lvl) +
						                               "; depth-first ordering descends one at a time, "
						                               "so this element's parent is missing")));
						errors.push_back(Value::STRUCT(std::move(error_values)));
					}
					// A document root is STRUCTURE, not prose: it carries no content. Teague's
					// ruling, 2026-09-21. Provenance and file-scoped facts go in `attributes`
					// (a filename, an ordinal, a byte offset), which is what a reader mapping
					// one file to one document hangs its file-level facts on.
					//
					// Checked because the alternative leaks: measured on this build before the
					// rule, a root carrying 'LEAKED ROOT TEXT' came back out of
					// duck_blocks_to_text and duck_blocks_render_ansi as document prose, and as
					// a body row from duck_blocks_body. panduck measured the same shape in their
					// writer (duckdb_panduck#81), where it was fabricated as a Para. Refusing the
					// content at the source makes all of that unreachable in valid data, which is
					// cheaper than a skip in every reader.
					if (is_document_root && !GetElementStringField(block, BlockTypes::CONTENT_IDX).empty()) {
						child_list_t<Value> error_values;
						error_values.push_back(make_pair("element_order", Value(element_order)));
						error_values.push_back(make_pair("field", Value("content")));
						error_values.push_back(make_pair(
						    "message", Value("document root carries content; the root is structure and carries "
						                     "none -- put file-scoped facts in attributes")));
						errors.push_back(Value::STRUCT(std::move(error_values)));
					}
					prev_level = lvl;
					has_prev_level = true;
				}
			}

			// Check kind is valid
			if (!kind.empty() && VALID_KINDS.find(kind) == VALID_KINDS.end()) {
				child_list_t<Value> error_values;
				error_values.push_back(make_pair("element_order", Value(element_order)));
				error_values.push_back(make_pair("field", Value("kind")));
				error_values.push_back(
				    make_pair("message", Value("Invalid kind '" + kind + "'; see duck_block_kind_names()")));
				errors.push_back(Value::STRUCT(std::move(error_values)));
			}

			// Check element_type is non-empty
			if (element_type.empty()) {
				child_list_t<Value> error_values;
				error_values.push_back(make_pair("element_order", Value(element_order)));
				error_values.push_back(make_pair("field", Value("element_type")));
				error_values.push_back(make_pair("message", Value("element_type cannot be empty")));
				errors.push_back(Value::STRUCT(std::move(error_values)));
			}

			// Check encoding is valid
			if (!encoding.empty() && !IsValidEncoding(encoding)) {
				child_list_t<Value> error_values;
				error_values.push_back(make_pair("element_order", Value(element_order)));
				error_values.push_back(make_pair("field", Value("encoding")));
				error_values.push_back(make_pair("message", Value("Invalid encoding '" + encoding + "'")));
				errors.push_back(Value::STRUCT(std::move(error_values)));
			}

			// Check element_order is non-negative
			if (element_order < 0) {
				child_list_t<Value> error_values;
				error_values.push_back(make_pair("element_order", Value(element_order)));
				error_values.push_back(make_pair("field", Value("element_order")));
				error_values.push_back(make_pair("message", Value("element_order must be non-negative")));
				errors.push_back(Value::STRUCT(std::move(error_values)));
			}

			// Check for duplicate element_order
			if (element_order >= 0 && seen_orders.count(element_order)) {
				child_list_t<Value> error_values;
				error_values.push_back(make_pair("element_order", Value(element_order)));
				error_values.push_back(make_pair("field", Value("element_order")));
				error_values.push_back(make_pair("message", Value("Duplicate element_order value")));
				errors.push_back(Value::STRUCT(std::move(error_values)));
			}
			seen_orders.insert(element_order);
		}

		child_list_t<Value> result_values;
		// ---- Rules over the LIST (spec: "Validation over a list"), field = 'list'.
		// Every rule above is a predicate on one element; these are properties of the
		// sequence, which is where the cross-producer divergences live (issue #29):
		// markdown started element_order at 1 and every element passed "non-negative".
		auto list_error = [&](int32_t order, const string &message) {
			child_list_t<Value> ev;
			ev.push_back(make_pair("element_order", Value(order)));
			ev.push_back(make_pair("field", Value("list")));
			ev.push_back(make_pair("message", Value(message)));
			errors.push_back(Value::STRUCT(std::move(ev)));
		};
		{
			// L1: dense from 0 in list order.
			int32_t expected = 0;
			bool first = true;
			for (auto &block : blocks_list) {
				if (block.IsNull()) {
					continue;
				}
				auto order = GetElementIntField(block, BlockTypes::ELEMENT_ORDER_IDX, -1);
				if (first) {
					first = false;
					if (order != 0) {
						list_error(order, "element_order starts at " + std::to_string(order) + "; must start at 0");
					}
				} else if (order != expected) {
					list_error(order, "element_order gap after " + std::to_string(expected - 1));
				}
				expected = order + 1;
			}
			// L2: shallowest element at level 1.
			int32_t min_level = 0;
			int32_t min_order = 0;
			bool seen_level = false;
			for (auto &block : blocks_list) {
				if (block.IsNull()) {
					continue;
				}
				auto lvl = GetElementIntField(block, BlockTypes::LEVEL_IDX, 1);
				if (!seen_level || lvl < min_level) {
					seen_level = true;
					min_level = lvl;
					min_order = GetElementIntField(block, BlockTypes::ELEMENT_ORDER_IDX, 0);
				}
			}
			if (min_level > 1) {
				list_error(min_order,
				           "shallowest element is at level " + std::to_string(min_level) + "; top level is 1");
			}
			// L4 + L5: required ancestors, via a stack of (level, kind, type) that is
			// popped back to strictly shallower entries at each element.
			struct Frame {
				int32_t level;
				string kind;
				string type;
			};
			vector<Frame> stack;
			// L6 (1.4): a value tree's leaves sit STRICTLY deeper than their root. An
			// inline emitted at a value ROOT's own level reads as that root's sibling, so
			// the subtree walk in duck_blocks_body ends before it and the metadata text
			// leaks into body. Tracked as duck_blocks_body walks it: a value row opens a
			// subtree only when none is open, rows deeper than the root are inside it (a
			// nested value row there is not a new root, and an inline beside it is legal),
			// and the first row at or above the root's level closes it -- if that row is
			// an inline at exactly the root's level, it is the unindented leaf. Only
			// inline leaves are checkable: an unindented MetaBlocks child is a block at
			// the root's level, byte-identical to the normal end of a value subtree.
			bool value_open = false;
			int32_t value_root_level = 0, value_root_order = 0;
			for (auto &block : blocks_list) {
				if (block.IsNull()) {
					continue;
				}
				auto lvl = GetElementIntField(block, BlockTypes::LEVEL_IDX, 1);
				auto kind = GetElementStringField(block, BlockTypes::KIND_IDX);
				auto type = GetElementStringField(block, BlockTypes::ELEMENT_TYPE_IDX);
				auto order = GetElementIntField(block, BlockTypes::ELEMENT_ORDER_IDX, 0);
				if (value_open && lvl <= value_root_level) {
					value_open = false;
					if (kind == BlockTypes::KIND_INLINE && lvl == value_root_level) {
						list_error(order,
						           "inline at " + std::to_string(order) + " follows value root at " +
						               std::to_string(value_root_order) +
						               " at the same level; a value tree's leaves must be deeper than their root");
					}
				}
				if (!value_open && kind == BlockTypes::KIND_VALUE) {
					value_open = true;
					value_root_level = lvl;
					value_root_order = order;
				}
				while (!stack.empty() && stack.back().level >= lvl) {
					stack.pop_back();
				}
				const char *parent = BlockTypes::ImplicitParentOf(type.c_str(), kind.c_str());
				if (parent[0] != '\0') {
					bool satisfied = false;
					for (auto &f : stack) {
						if (kind == BlockTypes::KIND_INLINE) {
							// An inline needs a non-inline above it: a block, or a `value`
							// element, whose inline children belong to that value (spec,
							// "the inlines under a value belong to that value").
							if (f.kind != BlockTypes::KIND_INLINE) {
								satisfied = true;
								break;
							}
							continue;
						}
						if (f.kind == BlockTypes::KIND_BLOCK &&
						    BlockTypes::RequiresAncestor(type.c_str(), kind.c_str(), f.type.c_str())) {
							satisfied = true;
							break;
						}
					}
					if (!satisfied) {
						if (kind == BlockTypes::KIND_INLINE) {
							list_error(order, "inline at " + std::to_string(order) + " has no block or value parent");
						} else {
							list_error(order,
							           type + " at " + std::to_string(order) + " has no " + parent + " ancestor");
						}
					}
				}
				stack.push_back({lvl, kind, type});
			}
		}

		result_values.push_back(make_pair("valid", Value(errors.empty())));
		result_values.push_back(make_pair("errors", Value::LIST(error_struct_type, std::move(errors))));
		result.SetValue(i, Value::STRUCT(std::move(result_values)));
	}
}

void ValidationFunctions::DbBlocksLintFun(DataChunk &args, ExpressionState &state, Vector &result) {
	auto &blocks_vec = args.data[0];

	// Define warning struct type
	child_list_t<LogicalType> warning_struct_children;
	warning_struct_children.push_back(make_pair("severity", LogicalType::VARCHAR));
	warning_struct_children.push_back(make_pair("message", LogicalType::VARCHAR));
	warning_struct_children.push_back(make_pair("element_order", LogicalType::INTEGER));
	auto warning_struct_type = LogicalType::STRUCT(std::move(warning_struct_children));

	auto count = args.size();

	for (idx_t i = 0; i < count; i++) {
		auto blocks_val = blocks_vec.GetValue(i);

		// Handle NULL input
		if (blocks_val.IsNull()) {
			result.SetValue(i, Value::LIST(warning_struct_type, vector<Value>()));
			continue;
		}

		auto &blocks_list = ListValue::GetChildren(blocks_val);
		vector<Value> warnings;

		int32_t last_heading_level = 0;
		int32_t last_order = -1;

		// A container that owns nothing. Per the spec a container's children follow it
		// at level + 1, so a container whose next BLOCK is at its own depth or shallower
		// owns no children -- and the blocks that were meant to be inside it are now
		// siblings. That renders as an empty container with its content beside it, which
		// on a rendered page LOOKS CORRECT: the text sits where a reader expects it and
		// nothing is missing, so eyeballing output never finds it.
		//
		// Found live in the portfolio: panduck's epub reader emitted blockquote and its
		// paragraph both at NULL level, and webbed's HTML writer -- which expresses
		// containment through level -- closed the blockquote before the paragraph
		// rendered. Nothing flagged it, because duck_blocks_validate() called that shape
		// valid and the only lint it produced was "empty content in blockquote", which is
		// adjacent to the defect rather than on it.
		int32_t open_container_depth = -1;
		string open_container_type;
		int32_t open_container_order = 0;

		// NEAREST STRICTLY-SHALLOWER PRECEDING ROW, as a monotonic stack of
		// (depth, kind, element_type). Replaces a backward scan from j to 0, which was
		// QUADRATIC in the common case rather than a rare one: the scan stopped at the
		// first shallower row, and in a flat document -- a long run of level-1 siblings,
		// which is what most markdown is -- no row is EVER shallower, so every block
		// walked back to row 0. N paragraphs cost N^2/2 iterations, each one a
		// StructValue::GetChildren plus a field extract.
		//
		// Same answer, by the monotonic-stack argument: popping only removes entries at
		// depth >= the current row, so a row SHALLOWER than the current one can never be
		// popped by a deeper one, and the nearest such row is always what back() holds.
		// NULL rows are skipped before the push, exactly as the scan skipped them.
		struct LintAncestor {
			int32_t depth;
			string kind;
			string element_type;
		};
		vector<LintAncestor> ancestors;

		// A held "empty content" candidate, cancelled if the next element is deeper.
		string pending_empty_type;
		int32_t pending_empty_order = 0;
		int32_t pending_empty_depth = 0;

		// Indexed rather than a range-for: the 6.0 `plain` lint below has to look at the
		// element BEFORE this one and at the one after, because whether a text run is an
		// only child is not knowable from the run itself.
		for (idx_t j = 0; j < blocks_list.size(); j++) {
			auto &block = blocks_list[j];
			if (block.IsNull()) {
				continue;
			}

			auto element_type = GetElementStringField(block, BlockTypes::ELEMENT_TYPE_IDX);
			auto content = GetElementStringField(block, BlockTypes::CONTENT_IDX);
			auto element_order = GetElementIntField(block, BlockTypes::ELEMENT_ORDER_IDX, 0);
			auto block_kind = GetElementStringField(block, BlockTypes::KIND_IDX);

			// Popped, READ, then pushed -- in that order, and immediately, so that a
			// `continue` later in this body cannot leave the stack describing a row that
			// was never pushed. nearest_* is a copy for the same reason.
			auto &row_children = StructValue::GetChildren(block);
			const bool row_level_null =
			    BlockTypes::LEVEL_IDX >= row_children.size() || row_children[BlockTypes::LEVEL_IDX].IsNull();
			const int32_t row_depth = row_level_null ? 1 : GetElementIntField(block, BlockTypes::LEVEL_IDX, 1);
			while (!ancestors.empty() && ancestors.back().depth >= row_depth) {
				ancestors.pop_back();
			}
			const bool has_nearest = !ancestors.empty();
			const int32_t nearest_depth = has_nearest ? ancestors.back().depth : 0;
			const string nearest_kind = has_nearest ? ancestors.back().kind : string();
			const string nearest_type = has_nearest ? ancestors.back().element_type : string();
			ancestors.push_back(LintAncestor {row_depth, block_kind, element_type});

			if (!pending_empty_type.empty()) {
				auto &cur_children = StructValue::GetChildren(block);
				const bool cur_null =
				    BlockTypes::LEVEL_IDX >= cur_children.size() || cur_children[BlockTypes::LEVEL_IDX].IsNull();
				const int32_t cur_depth = cur_null ? 1 : GetElementIntField(block, BlockTypes::LEVEL_IDX, 1);
				// Suppress when the structural warning below covers the same element:
				// "empty" and "owns no children" are one fact, and reporting it twice is
				// the noise that camouflages signal.
				const bool covered_by_structural =
				    !open_container_type.empty() && open_container_order == pending_empty_order;
				if (cur_depth <= pending_empty_depth && !covered_by_structural) {
					child_list_t<Value> warning_values;
					warning_values.push_back(make_pair("severity", Value("info")));
					warning_values.push_back(make_pair(
					    "message", Value("Empty " + pending_empty_type + " element: no content and no children")));
					warning_values.push_back(make_pair("element_order", Value(pending_empty_order)));
					warnings.push_back(Value::STRUCT(std::move(warning_values)));
				}
				pending_empty_type.clear();
			}

			if (block_kind == BlockTypes::KIND_BLOCK) {
				// NULL level means depth 1 -- a top-level element is not nested.
				auto &lvl_children = StructValue::GetChildren(block);
				const bool level_is_null =
				    BlockTypes::LEVEL_IDX >= lvl_children.size() || lvl_children[BlockTypes::LEVEL_IDX].IsNull();
				const int32_t depth = level_is_null ? 1 : GetElementIntField(block, BlockTypes::LEVEL_IDX, 1);

				if (open_container_depth >= 0 && depth <= open_container_depth) {
					child_list_t<Value> warning_values;
					warning_values.push_back(make_pair("severity", Value("warning")));
					// States the OBSERVATION, not an intent. Two elements at the same depth
					// are siblings, and an empty container beside a sibling is legal --
					// webbed established that while checking a defect I had wrongly
					// relayed as theirs. It is still worth a warning, because a producer
					// that meant the next block as content produces exactly this and the
					// result renders as text sitting where a reader expects it.
					warning_values.push_back(make_pair(
					    "message", Value(open_container_type + " at depth " + std::to_string(open_container_depth) +
					                     " owns no children: the next block is at depth " + std::to_string(depth) +
					                     ", so it is a SIBLING rather than content. Legal, but if that block was "
					                     "meant to be inside, it will render outside.")));
					warning_values.push_back(make_pair("element_order", Value(open_container_order)));
					warnings.push_back(Value::STRUCT(std::move(warning_values)));
				}

				// A container that CARRIES CONTENT legitimately owns no children -- that is
				// spec v1.0's rule, restored: content is populated iff the container has a
				// single text child, so `duck_block_list_item('a')` is complete on its own.
				// Only an EMPTY container followed by a sibling is worth flagging.
				//
				// Without the content test this rule fired on every conforming v1-shaped
				// container, because it was written while 2.0 said containers never carry
				// content. A lint that encodes a superseded rule reports correct data as
				// broken -- the same defect as the "level should be NULL on headings"
				// warning removed in 3.0, and the test suite caught it the same way.
				// A NOTE'S BODY IS A DEFINITION, NOT A CHILD (spec, Teague's ruling 2026-09-24).
				// A block whose nearest SHALLOWER row is an inline is the excluded shape:
				// pandoc's `Note [Block]` transcribed literally. It validates today, and that
				// is the problem -- IsBody is `kind IN (block, inline) AND element_type <>
				// metadata` and the subtree walk excludes only value and metadata ancestors,
				// so NEITHER DISTINGUISHES CONTAINMENT DIRECTION. Measured on the served
				// build: duck_blocks_body returns the note body, duck_blocks_to_text renders
				// it into the main flow, duck_blocks_validate says valid. The footnote's text
				// appears TWICE and the duplication reads as correct output.
				//
				// LINT rather than a validation refusal: Teague's call, and panduck measured
				// zero occurrences across all eleven of their readers, so nothing in the fleet
				// emits it today -- a refusal would break only an emitter nobody has found,
				// while an advisory names the rule for the reader who would otherwise
				// rediscover it as a footnote appearing twice.
				//
				// The container tracker above is block-only (open_container_* is set inside
				// this same KIND_BLOCK branch and reset for any non-container block), so an
				// inline never opens a container and this cannot double-report with the
				// "owns no children" warning.
				if (has_nearest && nearest_kind == BlockTypes::KIND_INLINE) {
					child_list_t<Value> warning_values;
					warning_values.push_back(make_pair("severity", Value("warning")));
					warning_values.push_back(make_pair(
					    "message",
					    Value(element_type + " at depth " + std::to_string(depth) + " is nested under the inline " +
					          nearest_type + " at depth " + std::to_string(nearest_depth) +
					          ": a block's container is a block or a value, never an inline. If this is a note "
					          "body, the anchor carries attributes['id'] and the body sits at document level "
					          "bearing the matching id. As written, duck_blocks_body returns this block and "
					          "duck_blocks_to_text renders it into the main flow, so its text appears twice.")));
					warning_values.push_back(make_pair("element_order", Value(element_order)));
					warnings.push_back(Value::STRUCT(std::move(warning_values)));
				}

				const bool is_container =
				    content.empty() &&
				    (element_type == BlockTypes::TYPE_DIV || element_type == BlockTypes::TYPE_SECTION ||
				     element_type == BlockTypes::TYPE_FIGURE || element_type == BlockTypes::TYPE_CAPTION ||
				     element_type == BlockTypes::TYPE_BLOCKQUOTE || element_type == BlockTypes::TYPE_LIST ||
				     element_type == BlockTypes::TYPE_LIST_ITEM);
				if (is_container) {
					open_container_depth = depth;
					open_container_type = element_type;
					open_container_order = element_order;
				} else {
					open_container_depth = -1;
				}
			}

			// Check for heading level skips
			if (element_type == BlockTypes::TYPE_HEADING) {
				auto heading_level_str = GetElementAttribute(block, BlockTypes::ATTR_HEADING_LEVEL);
				int32_t heading_level = 1;
				if (!heading_level_str.empty()) {
					heading_level =
					    ParseInt32OrDefault(heading_level_str, GetElementIntField(block, BlockTypes::LEVEL_IDX, 1));
				} else {
					heading_level = GetElementIntField(block, BlockTypes::LEVEL_IDX, 1);
				}

				if (last_heading_level > 0 && heading_level > last_heading_level + 1) {
					child_list_t<Value> warning_values;
					warning_values.push_back(make_pair("severity", Value("warning")));
					warning_values.push_back(
					    make_pair("message", Value("Heading level skipped from h" + std::to_string(last_heading_level) +
					                               " to h" + std::to_string(heading_level))));
					warning_values.push_back(make_pair("element_order", Value(element_order)));
					warnings.push_back(Value::STRUCT(std::move(warning_values)));
				}
				last_heading_level = heading_level;

				// FIELD SEMANTICS. `level` is structural nesting depth; a heading's
				// h1-h6 belongs in attributes['heading_level']. The spec calls this
				// out by name because it is the oldest trap here -- and `level` has
				// since been read three different ways by three implementations,
				// every one of them using the documented field name. Names alone are
				// not a specification.
				//
				// A heading carrying BOTH is CORRECT and required, not a conflict. The
				// two numbers are independent: `level` is the heading's structural depth
				// in the document tree, attributes['heading_level'] is its semantic rank
				// (h1..h6). A top-level h2 is level 1 with heading_level 2.
				//
				// This used to WARN on exactly that, telling producers `level` "should be
				// NULL on headings". That rule encoded the NULL-at-top-level convention
				// which was never approved, and it flagged conforming data as suspect --
				// a linter arguing against the spec it exists to enforce. Removed rather
				// than inverted: there is nothing to warn about here.
			}

			// A heading with no heading_level carries NO rank information under 3.0,
			// because `level` is structural depth and never semantic. A consumer's only
			// remaining move is to guess. As of 2026-08-31 duckdb_markdown's writer
			// guessed by falling back to `level` -- a fair reading while the spec said
			// headings carried NULL there, and under 3.0 it renders a heading's DEPTH as
			// its RANK: a heading inside two containers becomes h3 whatever it is.
			//
			// Stated in the PAST TENSE and dated deliberately. It was reported by that
			// session rather than measured here, and they have been migrating since, so
			// writing it as current behaviour would put an unverified claim about
			// someone else's code into the reason for a lint that outlives both.
			//
			// Warning rather than error: the data is recoverable by defaulting to 1,
			// and both producers here always emit the attribute, so this only reaches
			// third-party blocks. But it is the attribute that carries the meaning, so
			// its absence is worth saying out loud rather than leaving each consumer to
			// invent a fallback.
			if (element_type == BlockTypes::TYPE_HEADING &&
			    GetElementAttribute(block, BlockTypes::ATTR_HEADING_LEVEL).empty()) {
				child_list_t<Value> warning_values;
				warning_values.push_back(make_pair("severity", Value("warning")));
				warning_values.push_back(make_pair(
				    "message", Value("heading without attributes['heading_level']: its rank is unspecified. Do NOT "
				                     "fall back to `level`, which is structural depth, not rank.")));
				warning_values.push_back(make_pair("element_order", Value(element_order)));
				warnings.push_back(Value::STRUCT(std::move(warning_values)));
			}

			// `generic` exists to make an unmapped construct VISIBLE. Without
			// source_type it records that something was lost but not what, which
			// defeats the point of the backstop.
			if (element_type == BlockTypes::TYPE_GENERIC &&
			    GetElementAttribute(block, BlockTypes::ATTR_SOURCE_TYPE).empty()) {
				child_list_t<Value> warning_values;
				warning_values.push_back(make_pair("severity", Value("warning")));
				warning_values.push_back(
				    make_pair("message", Value("generic without attributes['source_type']: the gap is recorded but not "
				                               "identifiable")));
				warning_values.push_back(make_pair("element_order", Value(element_order)));
				warnings.push_back(Value::STRUCT(std::move(warning_values)));
			}

			// Empty content is only worth reporting when the element carries NOTHING --
			// no content AND no children. As written it fired on every conforming
			// container -- it was built while spec 2.0 said a container carries no
			// content of its own, a rule 6.1 has since replaced with v1's -- and on
			// every rich paragraph, whose text is in inline children. So the rule
			// reported correct code as suspicious.
			//
			// That is not merely noise. panduck measured a real defect whose only
			// nearby lint line was one of FOUR identical-looking "empty content" infos,
			// three of them benign -- it made the genuine problem look like the fourth
			// instance of a harmless pattern. A rule that fires on correct code does
			// not just add lines, it camouflages the lines that matter.
			//
			// Deferred rather than emitted: whether an element has children is only
			// knowable from what follows it, so the candidate is held and cancelled if
			// the next element is deeper.
			if (content.empty() && element_type != BlockTypes::TYPE_HR && element_type != BlockTypes::TYPE_IMAGE &&
			    element_type != BlockTypes::INLINE_IMAGE && element_type != BlockTypes::TYPE_RAW &&
			    element_type != BlockTypes::INLINE_SPACE && element_type != BlockTypes::INLINE_SOFTBREAK &&
			    element_type != BlockTypes::INLINE_LINEBREAK) {
				auto &pe_children = StructValue::GetChildren(block);
				const bool pe_null =
				    BlockTypes::LEVEL_IDX >= pe_children.size() || pe_children[BlockTypes::LEVEL_IDX].IsNull();
				pending_empty_type = element_type;
				pending_empty_order = element_order;
				pending_empty_depth = pe_null ? 1 : GetElementIntField(block, BlockTypes::LEVEL_IDX, 1);
			}

			// SPEC 6.0: a `plain` that is the ONLY child of a container whose own content
			// is empty. That text belongs in the container's `content` -- v1's content
			// rule, which says content is populated iff the container has a single text
			// child, and a lone `plain` IS one.
			//
			// Emitted as a lint rather than an error: the 5.0 shape still converts and
			// still renders, so data written against it is readable. But it is the shape
			// where a container with a single text child has TWO representations, which
			// is what every spec version since 2.0 has existed to remove -- and the four
			// extensions vendoring this vocabulary need something that OBJECTS rather
			// than a paragraph of prose in a spec document. The `level` drift got a year
			// of prose and no check, and that is exactly why it drifted.
			if (element_type == BlockTypes::TYPE_PLAIN && block_kind == BlockTypes::KIND_BLOCK && j > 0) {
				auto &parent = blocks_list[j - 1];
				const int32_t plain_level = GetElementIntField(block, BlockTypes::LEVEL_IDX, -1);
				if (!parent.IsNull() && GetElementStringField(parent, BlockTypes::KIND_IDX) == BlockTypes::KIND_BLOCK &&
				    GetElementStringField(parent, BlockTypes::CONTENT_IDX).empty() && plain_level > 1 &&
				    GetElementIntField(parent, BlockTypes::LEVEL_IDX, -1) == plain_level - 1) {
					// Only a child, or does it have a block sibling? A sibling is what
					// makes `plain` correct, so the lint must look before it fires.
					bool has_block_sibling = false;
					for (idx_t k = j + 1; k < blocks_list.size(); k++) {
						if (blocks_list[k].IsNull()) {
							continue;
						}
						const int32_t k_level = GetElementIntField(blocks_list[k], BlockTypes::LEVEL_IDX, -1);
						if (k_level > plain_level) {
							continue; // the plain's own inlines
						}
						if (GetElementStringField(blocks_list[k], BlockTypes::KIND_IDX) == BlockTypes::KIND_BLOCK) {
							has_block_sibling = (k_level == plain_level);
						}
						break;
					}
					if (!has_block_sibling) {
						child_list_t<Value> warning_values;
						warning_values.push_back(make_pair("severity", Value("warning")));
						warning_values.push_back(make_pair(
						    "message", Value("`plain` is the only child of `" +
						                     GetElementStringField(parent, BlockTypes::ELEMENT_TYPE_IDX) +
						                     "`; its text belongs in that element's `content` (spec 6.0). `plain` is "
						                     "for a text run that has nowhere else to live -- beside block siblings, "
						                     "or at the top level.")));
						warning_values.push_back(make_pair("element_order", Value(element_order)));
						warnings.push_back(Value::STRUCT(std::move(warning_values)));
					}
				}
			}

			// AN element_type THAT IS NOT IN THE VOCABULARY. Nothing checked this until
			// 2026-09-01: `duck_blocks_validate` accepted `zzzz_not_a_type` as valid and
			// the linter said nothing, so the 43 declared type names were decorative from
			// a validation standpoint and any typo or private invention passed silently.
			//
			// Found by duckdb_markdown (2026-09-01), which at the time emitted
			// `frontmatter` where the vocabulary declares `metadata` and observed that
			// nothing objected -- "your 'what can this check not see' applied to the
			// thing that just checked me." markdown moved to `metadata` +
			// role='frontmatter' the same day (duckdb_markdown 26acf30); this is a
			// record of who found the gap, not a claim about their current output.
			//
			// A LINT, NOT AN ERROR, and the distinction is load-bearing: a consumer built
			// against an older vocabulary must still be able to read data written by a
			// newer producer. Rejecting an unknown type would make every additive spec
			// release break every consumer that had not upgraded yet, which is the
			// opposite of what MINOR is for. So it degrades: a name we do not know is
			// reported, not refused.
			//
			// `generic` is the declared backstop for a construct genuinely outside the
			// vocabulary -- it keeps the original name in attributes['source_type'] -- so
			// the message points there rather than implying the element is wrong.
			if (!element_type.empty()) {
				bool declared = false;
				for (auto &known : BlockTypes::AllTypeNames()) {
					if (known == element_type) {
						declared = true;
						break;
					}
				}
				if (!declared) {
					child_list_t<Value> warning_values;
					warning_values.push_back(make_pair("severity", Value("warning")));
					warning_values.push_back(
					    make_pair("message", Value("element_type '" + element_type +
					                               "' is not in the vocabulary (duck_block_type_names()). If this "
					                               "construct has no duck_block equivalent, use `generic` and keep "
					                               "the original name in attributes['source_type'], so it is visible "
					                               "as a gap rather than silently private.")));
					warning_values.push_back(make_pair("element_order", Value(element_order)));
					warnings.push_back(Value::STRUCT(std::move(warning_values)));
				}
			}

			// SPEC 5.0's SHAPES, which nothing checked. Raised by the panduck session:
			// "that is a breaking spec change with no instrument behind it, which is how
			// it survived here unnoticed" -- they had measured 5.0 as OPTIONAL because
			// the linter did not object, and correctly identified that as the wrong
			// instrument for a spec-version question rather than as permission.
			//
			// A producer can emit the superseded table and deflist shapes today and
			// every check in the portfolio passes: validate says valid, lint says
			// nothing, the conformance file says nothing. Both are FIDELITY losses
			// rather than discards -- the text survives, the structure does not -- which
			// is precisely why nothing noticed.
			//
			// Lints rather than errors, for the same reason as the unknown-type rule: a
			// consumer reading data written against an older spec must still read it.
			if (element_type == BlockTypes::TYPE_TABLE && !content.empty() &&
			    content.find("\"headers\"") == string::npos) {
				child_list_t<Value> warning_values;
				warning_values.push_back(make_pair("severity", Value("warning")));
				warning_values.push_back(
				    make_pair("message", Value("`table` content is not the spec 5.0 native schema. Emit "
				                               "{\"headers\":[...],\"rows\":[[...]]} and keep the verbatim Pandoc "
				                               "tuple in attributes['pandoc_ast'] -- the pre-5.0 raw tuple rendered "
				                               "as NOTHING in every consumer and put its serialisation into search "
				                               "results.")));
				warning_values.push_back(make_pair("element_order", Value(element_order)));
				warnings.push_back(Value::STRUCT(std::move(warning_values)));
			}
			// A `list` CARRYING CONTENT is the pre-structural shape: the items lived in
			// a JSON array in `content` instead of being `list_item` children.
			//
			// Nothing caught this, while the structurally identical pre-5.0 TABLE shape
			// warned -- the same asymmetry, one type over, and the list case is the more
			// damaging of the two. Reported by webbed, whose reader still emits it and
			// who measured what it costs: a NESTED list is not merely flattened, it is
			// CORRUPTED. `<ul><li>outer<ul><li>inner</li></ul></li></ul>` becomes
			// ["outerinner"] -- two items collapsed into one string with the words run
			// together and the nesting gone, indistinguishable from a document that
			// genuinely said "outerinner". `<ol start="3">` loses its start.
			//
			// The reader here never emits it: every list kind comes back with empty
			// content and encoding='text', so this cannot fire on conforming output.
			if (element_type == BlockTypes::TYPE_LIST && !content.empty()) {
				child_list_t<Value> warning_values;
				warning_values.push_back(make_pair("severity", Value("warning")));
				warning_values.push_back(
				    make_pair("message", Value("`list` carries content; its items belong in `list_item` children at "
				                               "level + 1. The pre-structural shape put them in a JSON array, which "
				                               "flattens nesting -- an outer item and its nested list come back as "
				                               "one run-together string that a consumer cannot tell from real text.")));
				warning_values.push_back(make_pair("element_order", Value(element_order)));
				warnings.push_back(Value::STRUCT(std::move(warning_values)));
			}
			if (element_type == BlockTypes::TYPE_DEFLIST) {
				child_list_t<Value> warning_values;
				warning_values.push_back(make_pair("severity", Value("warning")));
				warning_values.push_back(
				    make_pair("message", Value("`deflist` was superseded in spec 5.0 by `list` with "
				                               "attributes['list_type']='definition' and role='term'/'definition' "
				                               "on the items. Still accepted so stored data keeps converting, but "
				                               "nothing emits it -- a consumer that walks lists handles the new "
				                               "shape with no new code, which is what the change was for.")));
				warning_values.push_back(make_pair("element_order", Value(element_order)));
				warnings.push_back(Value::STRUCT(std::move(warning_values)));
			}

			// Check for code blocks without language
			if (element_type == BlockTypes::TYPE_CODE || element_type == BlockTypes::INLINE_CODE) {
				auto language = GetElementAttribute(block, "language");
				if (language.empty() && element_type == BlockTypes::TYPE_CODE) {
					child_list_t<Value> warning_values;
					warning_values.push_back(make_pair("severity", Value("info")));
					warning_values.push_back(make_pair("message", Value("Code block without language specified")));
					warning_values.push_back(make_pair("element_order", Value(element_order)));
					warnings.push_back(Value::STRUCT(std::move(warning_values)));
				}
			}

			// Check for large gaps in element_order
			if (last_order >= 0 && element_order > last_order + 10) {
				child_list_t<Value> warning_values;
				warning_values.push_back(make_pair("severity", Value("info")));
				warning_values.push_back(
				    make_pair("message", Value("Large gap in element_order (from " + std::to_string(last_order) +
				                               " to " + std::to_string(element_order) + ")")));
				warning_values.push_back(make_pair("element_order", Value(element_order)));
				warnings.push_back(Value::STRUCT(std::move(warning_values)));
			}
			last_order = element_order;
		}

		// A candidate held when the list ended has nothing after it, so nothing deeper.
		if (!pending_empty_type.empty()) {
			child_list_t<Value> warning_values;
			warning_values.push_back(make_pair("severity", Value("info")));
			warning_values.push_back(
			    make_pair("message", Value("Empty " + pending_empty_type + " element: no content and no children")));
			warning_values.push_back(make_pair("element_order", Value(pending_empty_order)));
			warnings.push_back(Value::STRUCT(std::move(warning_values)));
		}

		// POSITION, which no per-element check can see. Metadata keeps its SOURCE
		// position: front matter at the front, anything the source did not position at
		// the end. The ROLE is authoritative and the position corroborates it, so a role
		// that contradicts the position means one of the two is lying and a consumer
		// cannot tell which.
		//
		// Mirrored in vendor/duck_block_conformance.sql; test/check_conformance_macro.py
		// fails if the two disagree.
		{
			int32_t first_body_order = 2147483647;
			int32_t first_value_order = 2147483647;
			bool has_body = false, has_value = false;
			for (auto &elem : blocks_list) {
				if (elem.IsNull()) {
					continue;
				}
				auto &f = StructValue::GetChildren(elem);
				const string k = f[BlockTypes::KIND_IDX].IsNull() ? "" : f[BlockTypes::KIND_IDX].GetValue<string>();
				const string t =
				    f[BlockTypes::ELEMENT_TYPE_IDX].IsNull() ? "" : f[BlockTypes::ELEMENT_TYPE_IDX].GetValue<string>();
				const int32_t lv = f[BlockTypes::LEVEL_IDX].IsNull() ? 0 : f[BlockTypes::LEVEL_IDX].GetValue<int32_t>();
				const int32_t ord = f[BlockTypes::ELEMENT_ORDER_IDX].IsNull()
				                        ? 0
				                        : f[BlockTypes::ELEMENT_ORDER_IDX].GetValue<int32_t>();
				if (k == BlockTypes::KIND_BLOCK && lv == 1 && t != BlockTypes::TYPE_METADATA) {
					has_body = true;
					if (ord < first_body_order) {
						first_body_order = ord;
					}
				} else if (k == BlockTypes::KIND_VALUE) {
					has_value = true;
					if (ord < first_value_order) {
						first_value_order = ord;
					}
				}
			}
			for (auto &elem : blocks_list) {
				if (elem.IsNull()) {
					continue;
				}
				auto &f = StructValue::GetChildren(elem);
				const string k = f[BlockTypes::KIND_IDX].IsNull() ? "" : f[BlockTypes::KIND_IDX].GetValue<string>();
				const string t =
				    f[BlockTypes::ELEMENT_TYPE_IDX].IsNull() ? "" : f[BlockTypes::ELEMENT_TYPE_IDX].GetValue<string>();
				const int32_t lv = f[BlockTypes::LEVEL_IDX].IsNull() ? 0 : f[BlockTypes::LEVEL_IDX].GetValue<int32_t>();
				const int32_t ord = f[BlockTypes::ELEMENT_ORDER_IDX].IsNull()
				                        ? 0
				                        : f[BlockTypes::ELEMENT_ORDER_IDX].GetValue<int32_t>();
				string role;
				if (!f[BlockTypes::ATTRIBUTES_IDX].IsNull()) {
					for (auto &entry : MapValue::GetChildren(f[BlockTypes::ATTRIBUTES_IDX])) {
						if (entry.IsNull()) {
							continue;
						}
						auto &kv = StructValue::GetChildren(entry);
						if (kv.size() >= 2 && !kv[0].IsNull() && kv[0].GetValue<string>() == BlockTypes::ATTR_ROLE &&
						    !kv[1].IsNull()) {
							role = kv[1].GetValue<string>();
						}
					}
				}
				if (t == BlockTypes::TYPE_METADATA && role == BlockTypes::ROLE_FRONTMATTER && has_body &&
				    first_body_order < ord) {
					child_list_t<Value> wv;
					wv.push_back(make_pair("severity", Value("warning")));
					wv.push_back(
					    make_pair("message", Value("metadata with role='frontmatter' has body blocks before it; front "
					                               "matter is at the front, or the role is wrong")));
					wv.push_back(make_pair("element_order", Value(ord)));
					warnings.push_back(Value::STRUCT(std::move(wv)));
				}
				if (k == BlockTypes::KIND_BLOCK && lv == 1 && has_value && first_value_order < ord) {
					child_list_t<Value> wv;
					wv.push_back(make_pair("severity", Value("warning")));
					wv.push_back(
					    make_pair("message", Value("a top-level block follows kind='value' metadata; values are "
					                               "appended after the body, so nothing may come after them")));
					wv.push_back(make_pair("element_order", Value(ord)));
					warnings.push_back(Value::STRUCT(std::move(wv)));
				}
			}
		}

		result.SetValue(i, Value::LIST(warning_struct_type, std::move(warnings)));
	}
}

void ValidationFunctions::DbBlocksStructureFun(DataChunk &args, ExpressionState &state, Vector &result) {
	auto &blocks_vec = args.data[0];

	auto count = args.size();

	for (idx_t i = 0; i < count; i++) {
		auto blocks_val = blocks_vec.GetValue(i);

		int32_t block_count = 0;
		int32_t inline_count = 0;
		int32_t heading_count = 0;
		int32_t paragraph_count = 0;
		int32_t code_block_count = 0;
		int32_t list_count = 0;
		int32_t link_count = 0;
		int32_t image_count = 0;
		int32_t max_heading_level = 0;
		int32_t min_heading_level = 7;
		int64_t total_content_length = 0;

		// Handle NULL input
		if (!blocks_val.IsNull()) {
			auto &blocks_list = ListValue::GetChildren(blocks_val);

			for (auto &block : blocks_list) {
				if (block.IsNull()) {
					continue;
				}

				auto kind = GetElementStringField(block, BlockTypes::KIND_IDX);
				auto element_type = GetElementStringField(block, BlockTypes::ELEMENT_TYPE_IDX);
				auto content = GetElementStringField(block, BlockTypes::CONTENT_IDX);

				total_content_length += static_cast<int64_t>(content.length());

				if (kind == BlockTypes::KIND_BLOCK) {
					block_count++;
				} else if (kind == BlockTypes::KIND_INLINE) {
					inline_count++;
				}

				if (element_type == BlockTypes::TYPE_HEADING) {
					heading_count++;
					auto heading_level_str = GetElementAttribute(block, BlockTypes::ATTR_HEADING_LEVEL);
					int32_t heading_level = 1;
					if (!heading_level_str.empty()) {
						heading_level =
						    ParseInt32OrDefault(heading_level_str, GetElementIntField(block, BlockTypes::LEVEL_IDX, 1));
					} else {
						heading_level = GetElementIntField(block, BlockTypes::LEVEL_IDX, 1);
					}
					if (heading_level > max_heading_level)
						max_heading_level = heading_level;
					if (heading_level < min_heading_level)
						min_heading_level = heading_level;
				} else if (element_type == BlockTypes::TYPE_PARAGRAPH || element_type == BlockTypes::TYPE_PLAIN) {
					paragraph_count++;
				} else if (element_type == BlockTypes::TYPE_CODE) {
					code_block_count++;
				} else if (element_type == BlockTypes::TYPE_LIST) {
					list_count++;
				} else if (element_type == BlockTypes::INLINE_LINK) {
					link_count++;
				} else if (element_type == BlockTypes::TYPE_IMAGE || element_type == BlockTypes::INLINE_IMAGE) {
					image_count++;
				}
			}
		}

		// If no headings found, set min to 0
		if (min_heading_level == 7) {
			min_heading_level = 0;
		}

		child_list_t<Value> result_values;
		result_values.push_back(make_pair("block_count", Value(block_count)));
		result_values.push_back(make_pair("inline_count", Value(inline_count)));
		result_values.push_back(make_pair("heading_count", Value(heading_count)));
		result_values.push_back(make_pair("paragraph_count", Value(paragraph_count)));
		result_values.push_back(make_pair("code_block_count", Value(code_block_count)));
		result_values.push_back(make_pair("list_count", Value(list_count)));
		result_values.push_back(make_pair("link_count", Value(link_count)));
		result_values.push_back(make_pair("image_count", Value(image_count)));
		result_values.push_back(make_pair("max_heading_level", Value(max_heading_level)));
		result_values.push_back(make_pair("min_heading_level", Value(min_heading_level)));
		result_values.push_back(make_pair("total_content_length", Value(total_content_length)));

		result.SetValue(i, Value::STRUCT(std::move(result_values)));
	}
}

void ValidationFunctions::Register(ExtensionLoader &loader) {
	auto duck_block_list_type = BlockTypes::DuckBlockListType();

	// Define error struct type for validation
	child_list_t<LogicalType> error_struct_children;
	error_struct_children.push_back(make_pair("element_order", LogicalType::INTEGER));
	error_struct_children.push_back(make_pair("field", LogicalType::VARCHAR));
	error_struct_children.push_back(make_pair("message", LogicalType::VARCHAR));
	auto error_list_type = LogicalType::LIST(LogicalType::STRUCT(std::move(error_struct_children)));

	// Define result struct type for validation
	child_list_t<LogicalType> validate_result_children;
	validate_result_children.push_back(make_pair("valid", LogicalType::BOOLEAN));
	validate_result_children.push_back(make_pair("errors", error_list_type));
	auto validate_result_type = LogicalType::STRUCT(std::move(validate_result_children));

	// duck_blocks_validate(blocks LIST(duck_block)) -> STRUCT(valid, errors)
	auto validate_func =
	    ScalarFunction("duck_blocks_validate", {duck_block_list_type}, validate_result_type, DbBlocksValidateFun);
	RegisterScalarWithDesc(loader, validate_func, {"blocks"}, "Validate structural correctness of block list.",
	                       {"duck_blocks_validate(blocks)"});

	// Define warning struct type for lint
	child_list_t<LogicalType> warning_struct_children;
	warning_struct_children.push_back(make_pair("severity", LogicalType::VARCHAR));
	warning_struct_children.push_back(make_pair("message", LogicalType::VARCHAR));
	warning_struct_children.push_back(make_pair("element_order", LogicalType::INTEGER));
	auto warning_list_type = LogicalType::LIST(LogicalType::STRUCT(std::move(warning_struct_children)));

	// duck_blocks_lint(blocks LIST(duck_block)) -> LIST(STRUCT)
	auto lint_func = ScalarFunction("duck_blocks_lint", {duck_block_list_type}, warning_list_type, DbBlocksLintFun);
	RegisterScalarWithDesc(loader, lint_func, {"blocks"}, "Lint a block list for structural style and issues.",
	                       {"duck_blocks_lint(blocks)"});

	// Define structure result type
	child_list_t<LogicalType> structure_result_children;
	structure_result_children.push_back(make_pair("block_count", LogicalType::INTEGER));
	structure_result_children.push_back(make_pair("inline_count", LogicalType::INTEGER));
	structure_result_children.push_back(make_pair("heading_count", LogicalType::INTEGER));
	structure_result_children.push_back(make_pair("paragraph_count", LogicalType::INTEGER));
	structure_result_children.push_back(make_pair("code_block_count", LogicalType::INTEGER));
	structure_result_children.push_back(make_pair("list_count", LogicalType::INTEGER));
	structure_result_children.push_back(make_pair("link_count", LogicalType::INTEGER));
	structure_result_children.push_back(make_pair("image_count", LogicalType::INTEGER));
	structure_result_children.push_back(make_pair("max_heading_level", LogicalType::INTEGER));
	structure_result_children.push_back(make_pair("min_heading_level", LogicalType::INTEGER));
	structure_result_children.push_back(make_pair("total_content_length", LogicalType::BIGINT));
	auto structure_result_type = LogicalType::STRUCT(std::move(structure_result_children));

	// duck_blocks_structure(blocks LIST(duck_block)) -> STRUCT
	auto structure_func =
	    ScalarFunction("duck_blocks_structure", {duck_block_list_type}, structure_result_type, DbBlocksStructureFun);
	RegisterScalarWithDesc(loader, structure_func, {"blocks"}, "Analyze structural composition of a block list.",
	                       {"duck_blocks_structure(blocks)"});
}

} // namespace duckdb
