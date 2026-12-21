/**
 * tc_diag_table.h - Every diagnostic the compiler reports, one row each.
 *
 * The first table is Appendix A of the specification: X(id, code, rule name, severity).
 * tests/unit/test_diag_table.c holds it equal to the appendix. The second table holds the
 * compiler's own codes, those with no entry in the appendix: their rule name is empty.
 *
 * A report names its row through TC_RULE_<id>, so its code and severity come from here.
 */
#ifndef TC_DIAG_TABLE_H
#define TC_DIAG_TABLE_H

#include <stddef.h>
#include <stdint.h>

enum { TC_ERROR = 0, TC_WARNING = 1, TC_NOTE = 2 };

#define TC_DIAG_APPENDIX(X) \
    X(IMPORT_UNKNOWN_MODULE, "TCE01001", "import.unknown-module", TC_ERROR) \
    X(IMPORT_UNKNOWN_NAME, "TCE01002", "import.unknown-name", TC_ERROR) \
    X(IMPORT_LOCAL_NAME, "TCE01003", "import.local-name", TC_ERROR) \
    X(IMPORT_DUPLICATE_NAME, "TCE01004", "import.duplicate-name", TC_ERROR) \
    X(IMPORT_SHADOWED, "TCE01005", "import.shadowed", TC_ERROR) \
    X(IMPORT_SELF, "TCE01006", "import.self", TC_ERROR) \
    X(IMPORT_INDEX_NAMED, "TCE01007", "import.index-named", TC_ERROR) \
    X(IMPORT_AMBIGUOUS_MODULE, "TCE01008", "import.ambiguous-module", TC_ERROR) \
    X(IMPORT_UNDECLARED_DEPENDENCY, "TCE01009", "import.undeclared-dependency", TC_ERROR) \
    X(IMPORT_TEST_DEPENDENCY, "TCE01010", "import.test-dependency", TC_ERROR) \
    X(MODULE_RESERVED_STD, "TCE01011", "module.reserved-std", TC_ERROR) \
    X(IMPORT_AMBIGUOUS_PATH, "TCE01012", "import.ambiguous-path", TC_ERROR) \
    X(IMPORT_UNUSED, "TCW01800", "import.unused", TC_WARNING) \
    X(DECL_DUPLICATE_NAME, "TCE02001", "decl.duplicate-name", TC_ERROR) \
    X(NAMESPACE_NOT_A_VALUE, "TCE02002", "namespace.not-a-value", TC_ERROR) \
    X(DECL_USED_BEFORE_DECLARATION, "TCE02003", "decl.used-before-declaration", TC_ERROR) \
    X(TYPE_LOWERCASE_NAME, "TCE03001", "type.lowercase-name", TC_ERROR) \
    X(TYPE_INFINITE, "TCE03002", "type.infinite", TC_ERROR) \
    X(TYPE_ALIAS_CYCLE, "TCE03003", "type.alias-cycle", TC_ERROR) \
    X(TYPE_ARGUMENT_COUNT, "TCE03004", "type.argument-count", TC_ERROR) \
    X(TYPE_NOT_GENERIC, "TCE03005", "type.not-generic", TC_ERROR) \
    X(TYPE_NOT_A_TYPE, "TCE03006", "type.not-a-type", TC_ERROR) \
    X(TYPE_ARBITRARY_UNION, "TCE03007", "type.arbitrary-union", TC_ERROR) \
    X(TYPE_SELF_OUTSIDE, "TCE03008", "type.self-outside", TC_ERROR) \
    X(TYPE_NULLABLE_VOID, "TCE03009", "type.nullable-void", TC_ERROR) \
    X(GLOBAL_NOT_CONST, "TCE04001", "global.not-const", TC_ERROR) \
    X(GLOBAL_INITIALIZER_CYCLE, "TCE04002", "global.initializer-cycle", TC_ERROR) \
    X(GLOBAL_USED_BEFORE_DECLARATION, "TCE04004", "global.used-before-declaration", TC_ERROR) \
    X(VARIABLE_MISSING_INITIALIZER, "TCE04005", "variable.missing-initializer", TC_ERROR) \
    X(VARIABLE_MIXED_CONST, "TCE04006", "variable.mixed-const", TC_ERROR) \
    X(DESTRUCTURE_MISPLACED_SPREAD, "TCE04007", "destructure.misplaced-spread", TC_ERROR) \
    X(DESTRUCTURE_WRONG_KIND, "TCE04008", "destructure.wrong-kind", TC_ERROR) \
    X(VARIABLE_UNUSED, "TCW04800", "variable.unused", TC_WARNING) \
    X(FUNCTION_DUPLICATE_OVERLOAD, "TCE05001", "function.duplicate-overload", TC_ERROR) \
    X(FUNCTION_NO_COMMON_RESULT_TYPE, "TCE05002", "function.no-common-result-type", TC_ERROR) \
    X(FUNCTION_UNTYPED_PARAMETER, "TCE05003", "function.untyped-parameter", TC_ERROR) \
    X(FUNCTION_AMBIGUOUS_OVERLOAD, "TCE05004", "function.ambiguous-overload", TC_ERROR) \
    X(FUNCTION_GENERIC_OVERLOAD, "TCE05005", "function.generic-overload", TC_ERROR) \
    X(FUNCTION_DUPLICATE_PARAMETER, "TCE05006", "function.duplicate-parameter", TC_ERROR) \
    X(FUNCTION_REQUIRED_AFTER_DEFAULT, "TCE05007", "function.required-after-default", TC_ERROR) \
    X(FUNCTION_DEFAULT_TYPE_MISMATCH, "TCE05008", "function.default-type-mismatch", TC_ERROR) \
    X(FUNCTION_DEFAULT_REFERENCES_LOCAL, "TCE05009", "function.default-references-local", TC_ERROR) \
    X(FUNCTION_MISSING_RETURN, "TCE05010", "function.missing-return", TC_ERROR) \
    X(COROUTINE_DIRECT_CALL, "TCE05011", "coroutine.direct-call", TC_ERROR) \
    X(COROUTINE_YIELD_OUTSIDE, "TCE05012", "coroutine.yield-outside", TC_ERROR) \
    X(MAIN_INVALID_RESULT_TYPE, "TCE05013", "main.invalid-result-type", TC_ERROR) \
    X(MAIN_DUPLICATE, "TCE05014", "main.duplicate", TC_ERROR) \
    X(MAIN_INVALID_PARAMETERS, "TCE05015", "main.invalid-parameters", TC_ERROR) \
    X(FUNCTION_INTERFACE_DEFAULT, "TCE05016", "function.interface-default", TC_ERROR) \
    X(FUNCTION_RECURSIVE_RESULT_TYPE, "TCE05017", "function.recursive-result-type", TC_ERROR) \
    X(TUPLE_MISPLACED_TYPE, "TCE05018", "tuple.misplaced-type", TC_ERROR) \
    X(TUPLE_ARITY, "TCE05019", "tuple.arity", TC_ERROR) \
    X(TUPLE_NOT_DESTRUCTURED, "TCE05020", "tuple.not-destructured", TC_ERROR) \
    X(TUPLE_NESTED, "TCE05021", "tuple.nested", TC_ERROR) \
    X(TUPLE_MISPLACED_VALUE, "TCE05022", "tuple.misplaced-value", TC_ERROR) \
    X(FUNCTION_MISSING_RETURN_VALUE, "TCE05023", "function.missing-return-value", TC_ERROR) \
    X(COROUTINE_NOT_A_COROUTINE, "TCE05024", "coroutine.not-a-coroutine", TC_ERROR) \
    X(COROUTINE_MISSING_YIELD_VALUE, "TCE05025", "coroutine.missing-yield-value", TC_ERROR) \
    X(FUNCTION_GUARD_UNKNOWN_PARAMETER, "TCE05026", "function.guard-unknown-parameter", TC_ERROR) \
    X(FUNCTION_GUARD_NOT_NARROWING, "TCE05027", "function.guard-not-narrowing", TC_ERROR) \
    X(FUNCTION_CAPTURED_ASSIGNMENT, "TCE05028", "function.captured-assignment", TC_ERROR) \
    X(COROUTINE_NO_YIELD, "TCE05029", "coroutine.no-yield", TC_ERROR) \
    X(COROUTINE_MISSING_RETURN, "TCE05030", "coroutine.missing-return", TC_ERROR) \
    X(FUNCTION_NEVER_RETURNS, "TCE05031", "function.never-returns", TC_ERROR) \
    X(FUNCTION_REST_SHAPE, "TCE05032", "function.rest-shape", TC_ERROR) \
    X(FUNCTION_REST_DEFAULT, "TCE05033", "function.rest-default", TC_ERROR) \
    X(FUNCTION_REST_OVERLOAD, "TCE05034", "function.rest-overload", TC_ERROR) \
    X(FUNCTION_REST_CONTEXT, "TCE05035", "function.rest-context", TC_ERROR) \
    X(FUNCTION_REST_SPREAD, "TCE05036", "function.rest-spread", TC_ERROR) \
    X(FUNCTION_INCOMPLETE_RESULT_TYPE, "TCE05037", "function.incomplete-result-type", TC_ERROR) \
    X(FUNCTION_CONSTANT_LIMIT, "TCE05038", "function.constant-limit", TC_ERROR) \
    X(MAIN_MISSING, "TCE05039", "main.missing", TC_ERROR) \
    X(STYLE_FLOW_MARK, "TCW05800", "style.flow-mark", TC_WARNING) \
    X(GENERIC_DUPLICATE_PARAMETER, "TCE06001", "generic.duplicate-parameter", TC_ERROR) \
    X(GENERIC_BOUND_NOT_SATISFIED, "TCE06002", "generic.bound-not-satisfied", TC_ERROR) \
    X(GENERIC_MISSING_OPERATOR_CONSTRAINT, "TCE06003", "generic.missing-operator-constraint", TC_ERROR) \
    X(GENERIC_OPERATOR_NOT_SATISFIED, "TCE06004", "generic.operator-not-satisfied", TC_ERROR) \
    X(GENERIC_ARGUMENT_COUNT, "TCE06005", "generic.argument-count", TC_ERROR) \
    X(GENERIC_UNUSED_PARAMETER, "TCE06006", "generic.unused-parameter", TC_ERROR) \
    X(GENERIC_CANNOT_INFER, "TCE06007", "generic.cannot-infer", TC_ERROR) \
    X(GENERIC_EXPANDING_INSTANTIATION, "TCE06008", "generic.expanding-instantiation", TC_ERROR) \
    X(GENERIC_BOUND_CYCLE, "TCE06009", "generic.bound-cycle", TC_ERROR) \
    X(GENERIC_SHADOWED_TYPE_NAME, "TCE06010", "generic.shadowed-type-name", TC_ERROR) \
    X(GENERIC_PARAMETER_LIMIT, "TCE06011", "generic.parameter-limit", TC_ERROR) \
    X(EXTERN_PARAMETER_TYPE, "TCE07001", "extern.parameter-type", TC_ERROR) \
    X(EXTERN_RESULT_TYPE, "TCE07002", "extern.result-type", TC_ERROR) \
    X(EXTERN_NULLABLE_BASIC, "TCE07003", "extern.nullable-basic", TC_ERROR) \
    X(EXTERN_MISSING_RESULT_TYPE, "TCE07004", "extern.missing-result-type", TC_ERROR) \
    X(EXTERN_DEFAULT_VALUE, "TCE07005", "extern.default-value", TC_ERROR) \
    X(PROTOTYPE_NOT_A_STRUCT, "TCE08001", "prototype.not-a-struct", TC_ERROR) \
    X(PROTOTYPE_DUPLICATE, "TCE08002", "prototype.duplicate", TC_ERROR) \
    X(PROTOTYPE_GENERIC, "TCE08003", "prototype.generic", TC_ERROR) \
    X(PROTOTYPE_DUPLICATE_METHOD, "TCE08004", "prototype.duplicate-method", TC_ERROR) \
    X(PROTOTYPE_STATIC_METHOD, "TCE08005", "prototype.static-method", TC_ERROR) \
    X(PROTOTYPE_METHOD_SHADOWS_FIELD, "TCE08006", "prototype.method-shadows-field", TC_ERROR) \
    X(PROTOTYPE_OVERRIDE, "TCE08007", "prototype.override", TC_ERROR) \
    X(EXPR_MIXED_COALESCE, "TCE09001", "expr.mixed-coalesce", TC_ERROR) \
    X(EXPR_VOID_VALUE, "TCE09002", "expr.void-value", TC_ERROR) \
    X(EXPR_MIXED_NUMERIC_OPERANDS, "TCE09003", "expr.mixed-numeric-operands", TC_ERROR) \
    X(EXPR_BAD_CONCATENATION, "TCE09004", "expr.bad-concatenation", TC_ERROR) \
    X(EXPR_NUMBER_CONDITION, "TCE09005", "expr.number-condition", TC_ERROR) \
    X(EXPR_NULLABLE_BASIC_CONDITION, "TCE09006", "expr.nullable-basic-condition", TC_ERROR) \
    X(EXPR_BITWISE_FLOAT, "TCE09007", "expr.bitwise-float", TC_ERROR) \
    X(EXPR_INCOMPATIBLE_COMPARISON, "TCE09008", "expr.incompatible-comparison", TC_ERROR) \
    X(EXPR_BRACE_AFTER_ARROW, "TCE09009", "expr.brace-after-arrow", TC_ERROR) \
    X(EXPR_NO_COMMON_TYPE, "TCE09010", "expr.no-common-type", TC_ERROR) \
    X(MEMBER_UNKNOWN, "TCE09011", "member.unknown", TC_ERROR) \
    X(MEMBER_INSTANCE_THROUGH_TYPE, "TCE09012", "member.instance-through-type", TC_ERROR) \
    X(MEMBER_METHOD_VALUE, "TCE09013", "member.method-value", TC_ERROR) \
    X(MEMBER_NULLABLE_RECEIVER, "TCE09014", "member.nullable-receiver", TC_ERROR) \
    X(MEMBER_STATIC_THROUGH_VALUE, "TCE09015", "member.static-through-value", TC_ERROR) \
    X(INDEX_NOT_UINT, "TCE09016", "index.not-uint", TC_ERROR) \
    X(INDEX_TOO_MANY, "TCE09017", "index.too-many", TC_ERROR) \
    X(INDEX_IMMUTABLE_STRING, "TCE09018", "index.immutable-string", TC_ERROR) \
    X(EXPR_BAD_OPERAND, "TCE09019", "expr.bad-operand", TC_ERROR) \
    X(EXPR_UNSIGNED_NEGATION, "TCE09020", "expr.unsigned-negation", TC_ERROR) \
    X(EXPR_NULLABLE_OPERAND, "TCE09021", "expr.nullable-operand", TC_ERROR) \
    X(CALL_NOT_CALLABLE, "TCE09022", "call.not-callable", TC_ERROR) \
    X(CALL_ARGUMENT_COUNT, "TCE09023", "call.argument-count", TC_ERROR) \
    X(CALL_NULLABLE_CALLEE, "TCE09024", "call.nullable-callee", TC_ERROR) \
    X(NEW_NO_MATCHING_INIT, "TCE09025", "new.no-matching-init", TC_ERROR) \
    X(NEW_NOT_A_CLASS, "TCE09026", "new.not-a-class", TC_ERROR) \
    X(CAST_IMPOSSIBLE, "TCE09027", "cast.impossible", TC_ERROR) \
    X(CALL_AMBIGUOUS, "TCE09028", "call.ambiguous", TC_ERROR) \
    X(INDEX_AMBIGUOUS_REVERSE, "TCE09029", "index.ambiguous-reverse", TC_ERROR) \
    X(EXPR_NO_SERIALIZATION, "TCE09030", "expr.no-serialization", TC_ERROR) \
    X(NEW_MISSING_TYPE, "TCE09031", "new.missing-type", TC_ERROR) \
    X(CALL_NO_OVERLOAD_FOR_MEMBER, "TCE09032", "call.no-overload-for-member", TC_ERROR) \
    X(EXPR_THROW_NOT_STRING, "TCE09033", "expr.throw-not-string", TC_ERROR) \
    X(CALL_UNCALLED_CONSTRUCTOR, "TCE09034", "call.uncalled-constructor", TC_ERROR) \
    X(EXPR_IF_MISSING_ELSE, "TCE09036", "expr.if-missing-else", TC_ERROR) \
    X(DO_MISSING_RETURN, "TCE09037", "do.missing-return", TC_ERROR) \
    X(DO_JUMP_OUT, "TCE09038", "do.jump-out", TC_ERROR) \
    X(ASSIGN_NOT_A_TARGET, "TCE09039", "assign.not-a-target", TC_ERROR) \
    X(ASSIGN_CONST, "TCE09040", "assign.const", TC_ERROR) \
    X(ASSIGN_IMMUTABLE, "TCE09041", "assign.immutable", TC_ERROR) \
    X(LOOP_BREAK_OUTSIDE, "TCE09045", "loop.break-outside", TC_ERROR) \
    X(LOOP_CONTINUE_OUTSIDE, "TCE09046", "loop.continue-outside", TC_ERROR) \
    X(CALL_NO_MATCHING_OVERLOAD, "TCE09047", "call.no-matching-overload", TC_ERROR) \
    X(FOR_INVALID_INITIALIZER, "TCE09048", "for.invalid-initializer", TC_ERROR) \
    X(FOREACH_NOT_ITERABLE, "TCE09049", "foreach.not-iterable", TC_ERROR) \
    X(FOREACH_ZERO_STEP, "TCE09051", "foreach.zero-step", TC_ERROR) \
    X(OPERATOR_NOT_OVERLOADABLE, "TCE09052", "operator.not-overloadable", TC_ERROR) \
    X(OPERATOR_INVALID_SIGNATURE, "TCE09053", "operator.invalid-signature", TC_ERROR) \
    X(MEMBER_READ_ONLY, "TCE09054", "member.read-only", TC_ERROR) \
    X(SELECT_RECV_NOT_RECEIVER, "TCE09055", "select.recv-not-receiver", TC_ERROR) \
    X(SELECT_SEND_NOT_SENDER, "TCE09056", "select.send-not-sender", TC_ERROR) \
    X(SELECT_MISSING_DEFAULT, "TCE09057", "select.missing-default", TC_ERROR) \
    X(SELECT_DEFAULT_POSITION, "TCE09058", "select.default-position", TC_ERROR) \
    X(SELECT_DUPLICATE_DEFAULT, "TCE09059", "select.duplicate-default", TC_ERROR) \
    X(SELECT_EMPTY, "TCE09060", "select.empty", TC_ERROR) \
    X(STRING_INVALID_ARGUMENT, "TCE09061", "string.invalid-argument", TC_ERROR) \
    X(EXPR_THIS_OUTSIDE, "TCE09062", "expr.this-outside", TC_ERROR) \
    X(EXPR_CONSTANT_CONDITION, "TCW09800", "expr.constant-condition", TC_WARNING) \
    X(EXPR_KNOWN_CONDITION, "TCW09801", "expr.known-condition", TC_WARNING) \
    X(EXPR_UNNECESSARY_DENULL, "TCW09802", "expr.unnecessary-denull", TC_WARNING) \
    X(EXPR_UNNECESSARY_COALESCE, "TCW09803", "expr.unnecessary-coalesce", TC_WARNING) \
    X(MEMBER_UNNECESSARY_OPTIONAL, "TCW09804", "member.unnecessary-optional", TC_WARNING) \
    X(CALL_UNNECESSARY_OPTIONAL, "TCW09805", "call.unnecessary-optional", TC_WARNING) \
    X(IS_DECIDED, "TCW09806", "is.decided", TC_WARNING) \
    X(CAST_DECIDED, "TCW09807", "cast.decided", TC_WARNING) \
    X(EXPR_ASSIGNMENT_CONDITION, "TCW09809", "expr.assignment-condition", TC_WARNING) \
    X(EXPR_UNUSED_VALUE, "TCW09810", "expr.unused-value", TC_WARNING) \
    X(LITERAL_BAD_SUFFIX, "TCE10001", "literal.bad-suffix", TC_ERROR) \
    X(LITERAL_OUT_OF_RANGE, "TCE10002", "literal.out-of-range", TC_ERROR) \
    X(LITERAL_UNTERMINATED_STRING, "TCE10003", "literal.unterminated-string", TC_ERROR) \
    X(LITERAL_UNKNOWN_ESCAPE, "TCE10004", "literal.unknown-escape", TC_ERROR) \
    X(LITERAL_BAD_UNICODE_ESCAPE, "TCE10005", "literal.bad-unicode-escape", TC_ERROR) \
    X(LITERAL_BAD_SEPARATOR, "TCE10006", "literal.bad-separator", TC_ERROR) \
    X(LITERAL_NO_COMMON_ELEMENT_TYPE, "TCE10007", "literal.no-common-element-type", TC_ERROR) \
    X(LITERAL_UNTYPED_EMPTY_ARRAY, "TCE10008", "literal.untyped-empty-array", TC_ERROR) \
    X(LITERAL_BAD_SPREAD, "TCE10009", "literal.bad-spread", TC_ERROR) \
    X(LITERAL_UNNAMED_FIELD, "TCE10010", "literal.unnamed-field", TC_ERROR) \
    X(LITERAL_DUPLICATE_FIELD, "TCE10011", "literal.duplicate-field", TC_ERROR) \
    X(LITERAL_SPREAD_OVERRIDE_TYPE, "TCE10012", "literal.spread-override-type", TC_ERROR) \
    X(LITERAL_EMPTY_STRUCT, "TCE10013", "literal.empty-struct", TC_ERROR) \
    X(LITERAL_UNKNOWN_FIELD, "TCE10014", "literal.unknown-field", TC_ERROR) \
    X(LITERAL_AMBIGUOUS, "TCE10015", "literal.ambiguous", TC_ERROR) \
    X(LITERAL_MISSING_FIELD, "TCE10016", "literal.missing-field", TC_ERROR) \
    X(LITERAL_BAD_DIGIT, "TCE10017", "literal.bad-digit", TC_ERROR) \
    X(MATCH_NOT_EXHAUSTIVE, "TCE11001", "match.not-exhaustive", TC_ERROR) \
    X(PATTERN_CONSTRUCTOR_ARITY, "TCE11002", "pattern.constructor-arity", TC_ERROR) \
    X(PATTERN_TYPE_MISMATCH, "TCE11003", "pattern.type-mismatch", TC_ERROR) \
    X(PATTERN_DUPLICATE_BINDING, "TCE11004", "pattern.duplicate-binding", TC_ERROR) \
    X(PATTERN_BAD_REST, "TCE11005", "pattern.bad-rest", TC_ERROR) \
    X(PATTERN_DUPLICATE_FIELD, "TCE11006", "pattern.duplicate-field", TC_ERROR) \
    X(PATTERN_ALTERNATIVE_BINDINGS, "TCE11007", "pattern.alternative-bindings", TC_ERROR) \
    X(MATCH_UNREACHABLE_ARM, "TCW11801", "match.unreachable-arm", TC_WARNING) \
    X(MATCH_STATEMENT_NOT_EXHAUSTIVE, "TCW11800", "match.statement-not-exhaustive", TC_WARNING) \
    X(TYPE_MISMATCH, "TCE30001", "type.mismatch", TC_ERROR) \
    X(MUTABILITY_CONST_WRITE, "TCE30002", "mutability.const-write", TC_ERROR) \
    X(MUTABILITY_CONST_ARGUMENT, "TCE30003", "mutability.const-argument", TC_ERROR) \
    X(MUTABILITY_FLOW, "TCE30019", "mutability.outward-flow", TC_ERROR) \
    X(MUTABILITY_FRESH, "TCE30020", "mutability.freshness", TC_ERROR) \
    X(MUTABILITY_CONST_ESCAPE, "TCE30004", "mutability.const-escape", TC_ERROR) \
    X(FLOW_UNINITIALIZED, "TCE30006", "flow.uninitialized", TC_ERROR) \
    X(OPAQUE_ANONYMOUS, "TCE30008", "opaque.anonymous", TC_ERROR) \
    X(VARIANT_EMPTY, "TCE30009", "variant.empty", TC_ERROR) \
    X(VARIANT_DUPLICATE_CONSTRUCTOR, "TCE30010", "variant.duplicate-constructor", TC_ERROR) \
    X(VARIANT_DUPLICATE_FIELD, "TCE30011", "variant.duplicate-field", TC_ERROR) \
    X(INTERFACE_SELF_CALL, "TCE30012", "interface.self-call", TC_ERROR) \
    X(INTERFACE_INVALID_SUPERTYPE, "TCE30013", "interface.invalid-supertype", TC_ERROR) \
    X(INTERFACE_INHERITANCE_CYCLE, "TCE30014", "interface.inheritance-cycle", TC_ERROR) \
    X(TYPE_REDUNDANT_NULLABLE, "TCE30015", "type.redundant-nullable", TC_ERROR) \
    X(TYPE_CONST_BASIC, "TCE30016", "type.const-basic", TC_ERROR) \
    X(TYPE_REDUNDANT_CONST, "TCE30017", "type.redundant-const", TC_ERROR) \
    X(TYPE_CONST_IN_TEST, "TCE30018", "type.const-in-test", TC_ERROR) \
    X(FLOW_UNREACHABLE, "TCW30800", "flow.unreachable", TC_WARNING) \
    X(FLOW_INFINITE_LOOP, "TCW30801", "flow.infinite-loop", TC_WARNING) \
    X(MUTABILITY_INDIRECT_WRITE, "TCW30802", "mutability.indirect-write", TC_WARNING) \
    X(STRUCT_DUPLICATE_JOIN_FIELD, "TCE31001", "struct.duplicate-join-field", TC_ERROR) \
    X(STRUCT_OVERRIDE_NOT_SUBTYPE, "TCE31002", "struct.override-not-subtype", TC_ERROR) \
    X(STRUCT_OVERRIDE_UNKNOWN_FIELD, "TCE31003", "struct.override-unknown-field", TC_ERROR) \
    X(TYPE_BAD_JOIN, "TCE31004", "type.bad-join", TC_ERROR) \
    X(STRUCT_EMPTY, "TCE31005", "struct.empty", TC_ERROR) \
    X(STRUCT_DUPLICATE_FIELD, "TCE31006", "struct.duplicate-field", TC_ERROR) \
    X(STRUCT_FIELD_LIMIT, "TCE31007", "struct.field-limit", TC_ERROR) \
    X(ENUM_DECREASING_VALUE, "TCE32001", "enum.decreasing-value", TC_ERROR) \
    X(ENUM_VALUE_OUT_OF_RANGE, "TCE32002", "enum.value-out-of-range", TC_ERROR) \
    X(ENUM_EMPTY, "TCE32003", "enum.empty", TC_ERROR) \
    X(ENUM_DUPLICATE_CASE, "TCE32004", "enum.duplicate-case", TC_ERROR) \
    X(ENUM_INVALID_BACKING_TYPE, "TCE32005", "enum.invalid-backing-type", TC_ERROR) \
    X(CLASS_UNINITIALIZED_FIELD, "TCE33001", "class.uninitialized-field", TC_ERROR) \
    X(CLASS_USED_BEFORE_ASSIGNED, "TCE33002", "class.used-before-assigned", TC_ERROR) \
    X(CLASS_ESCAPE_BEFORE_INITIALIZED, "TCE33003", "class.escape-before-initialized", TC_ERROR) \
    X(CLASS_THIS_IN_INITIALIZER, "TCE33004", "class.this-in-initializer", TC_ERROR) \
    X(CLASS_UNTYPED_FIELD, "TCE33005", "class.untyped-field", TC_ERROR) \
    X(CLASS_DUPLICATE_MEMBER, "TCE33006", "class.duplicate-member", TC_ERROR) \
    X(CLASS_BARE_MEMBER, "TCE33007", "class.bare-member", TC_ERROR) \
    X(CLASS_STATIC_INSTANCE_ACCESS, "TCE33008", "class.static-instance-access", TC_ERROR) \
    X(CLASS_STATIC_TYPE_PARAMETER, "TCE33009", "class.static-type-parameter", TC_ERROR) \
    X(CLASS_LOCAL_MEMBER, "TCE33010", "class.local-member", TC_ERROR) \
    X(CLASS_MUTABLE_STATIC, "TCE33011", "class.mutable-static", TC_ERROR) \
    X(CLASS_STATIC_USED_BEFORE_INITIALIZED, "TCE33012", "class.static-used-before-initialized", TC_ERROR) \
    X(CLASS_UNINITIALIZED_STATIC, "TCE33013", "class.uninitialized-static", TC_ERROR) \
    X(CLASS_DIRECT_INIT_CALL, "TCE33014", "class.direct-init-call", TC_ERROR) \
    X(CLASS_BAD_INIT, "TCE33015", "class.bad-init", TC_ERROR) \
    X(CLASS_ANONYMOUS, "TCE33016", "class.anonymous", TC_ERROR) \
    X(CLASS_INVALID_SUPERTYPE, "TCE33017", "class.invalid-supertype", TC_ERROR) \
    X(IMPL_CONST_BINDING, "TCE33018", "impl.const-binding", TC_ERROR) \
    X(IMPL_STORAGE_KIND, "TCE33019", "impl.storage-kind", TC_ERROR) \
    X(IMPL_UNKNOWN_MEMBER, "TCE33020", "impl.unknown-member", TC_ERROR) \
    X(IMPL_NOT_A_TYPE, "TCE33021", "impl.not-a-type", TC_ERROR) \
    X(IMPL_NOT_AN_IMPL, "TCE33022", "impl.not-an-impl", TC_ERROR) \
    X(IMPL_GENERIC_METHOD, "TCE33023", "impl.generic-method", TC_ERROR) \
    X(IMPL_INIT, "TCE33024", "impl.init", TC_ERROR) \
    X(CLASS_OVERRIDE_MISMATCH, "TCE33026", "class.override-mismatch", TC_ERROR) \
    X(CLASS_OVERRIDE_NOTHING, "TCE33027", "class.override-nothing", TC_ERROR) \
    X(CLASS_INSTANTIATED_STATIC, "TCE33028", "class.instantiated-static", TC_ERROR) \
    X(IMPL_UNSATISFIED_REQUIREMENT, "TCE33029", "impl.unsatisfied-requirement", TC_ERROR) \
    X(IMPL_REQUIREMENT_NOT_INTERFACE, "TCE33030", "impl.requirement-not-interface", TC_ERROR) \
    X(IMPL_BINDING_COUNT, "TCE33031", "impl.binding-count", TC_ERROR) \
    X(CLASS_COROUTINE_METHOD, "TCE33032", "class.coroutine-method", TC_ERROR) \
    X(CLASS_UNCONDITIONAL_RECURSION, "TCW33800", "class.unconditional-recursion", TC_WARNING) \
    X(PROCESS_MUT_PARAMETER, "TCE34001", "process.mut-parameter", TC_ERROR) \
    X(PROCESS_SPAWN_METHOD, "TCE34008", "process.spawn-method", TC_ERROR) \
    X(SHARING_SHARED_WRITE, "TCE34009", "sharing.shared-write", TC_ERROR) \
    X(SHARING_UNPROVED_SAFETY, "TCE34010", "sharing.unproved-safety", TC_ERROR) \
    X(SHARED_NOT_A_HANDLE, "TCE34011", "shared.not-a-handle", TC_ERROR) \
    X(SHARED_INVALID_CAPTURE, "TCE34012", "shared.invalid-capture", TC_ERROR) \
    X(SHARED_INVALID_RESULT, "TCE34013", "shared.invalid-result", TC_ERROR) \
    X(SHARED_BODY_MAY_WAIT, "TCE34014", "shared.body-may-wait", TC_ERROR) \
    X(SHARED_PAYLOAD_ESCAPE, "TCE34015", "shared.payload-escape", TC_ERROR) \
    X(INBOX_INVALID_USE, "TCE34016", "inbox.invalid-use", TC_ERROR) \
    X(INBOX_NOT_DESTRUCTURED, "TCE34017", "inbox.not-destructured", TC_ERROR) \
    X(INBOX_LIVE_RECEIVER, "TCE34018", "inbox.live-receiver", TC_ERROR) \
    X(CONCURRENCY_UNCHECKED_RESULT, "TCE34019", "concurrency.unchecked-result", TC_ERROR) \
    X(CONCURRENCY_UNCHECKED_ELEMENT, "TCW34800", "concurrency.unchecked-element", TC_WARNING) \
    X(PROCESS_INVALID_ENTRY, "TCE34021", "process.invalid-entry", TC_ERROR) \
    X(CHANNEL_NOT_LIGHTWEIGHT, "TCE34022", "channel.not-lightweight", TC_ERROR) \
    X(BUILDER_INELIGIBLE_CAPTURE, "TCE34023", "builder.ineligible-capture", TC_ERROR) \
    X(BUILDER_UNPROVED_SAFETY, "TCE34024", "builder.unproved-safety", TC_ERROR) \
    X(BUILDER_OUTSIDE_REFERENCE, "TCE34025", "builder.outside-reference", TC_ERROR) \
    X(BUILDER_INVALID_TARGET, "TCE34026", "builder.invalid-target", TC_ERROR) \
    X(LEX_INVALID_UTF8, "TCE12001", "lex.invalid-utf8", TC_ERROR) \
    X(LEX_UNEXPECTED_CHARACTER, "TCE12002", "lex.unexpected-character", TC_ERROR) \
    X(LEX_UNTERMINATED_COMMENT, "TCE12003", "lex.unterminated-comment", TC_ERROR) \
    X(SYNTAX_SPLIT_OPERATOR, "TCE12004", "syntax.split-operator", TC_ERROR) \
    X(SYNTAX_SEMICOLON, "TCE12005", "syntax.semicolon", TC_ERROR) \
    X(SYNTAX_INVALID_SOURCE, "TCE12006", "syntax.invalid-source", TC_ERROR) \
    X(SYNTAX_NESTING_DEPTH, "TCE12007", "syntax.nesting-depth", TC_ERROR) \

#define TC_DIAG_COMPILER(X) \
    X(CONCURRENCY_SPAWN_SHARING, "TCN34900", "", TC_NOTE) \
    /* internal failures */ \
    X(TCE900, "TCE900", "", TC_ERROR) \
    /* implementation limits */ \
    X(TCW060, "TCW060", "", TC_WARNING) \
    /* rules the specification states without a code */ \
    X(TCE001, "TCE001", "", TC_ERROR) \
    X(TCE062, "TCE062", "", TC_ERROR) \
    X(TCE065, "TCE065", "", TC_ERROR) \
    X(TCE130, "TCE130", "", TC_ERROR) \
    /* checks the specification does not settle */ \
    X(TCW071, "TCW071", "", TC_WARNING) \
    X(TCW072, "TCW072", "", TC_WARNING)

typedef enum tc_rule {
#define X(id, code, name, severity) TC_RULE_##id,
    TC_DIAG_APPENDIX(X)
    TC_DIAG_COMPILER(X)
#undef X
    TC_RULE_COUNT
} tc_rule;

const char *tc_rule_code(tc_rule rule);
const char *tc_rule_name(tc_rule rule);          /* "" for a code the specification does not have */
int         tc_rule_is_warning(tc_rule rule);

typedef struct tc_diag {
    uint32_t line, col;           /* col 0: the report names a line only */
    tc_rule  rule;
    int      warn;                /* 1 = warning, 0 = error */
    const char *code;             /* tc_rule_code(rule) */
    const char *path;             /* attributed source file (stable storage) */
    char     msg[256];            /* formatted message (parallel mode prints from the record) */
    /* Optional nested explanation of WHY a relation failed — "field 'origin': …" →
     * "array element: …" → "'byte' is not converted to 'int' implicitly — write 'x as int'".
     * Owned by the diag; NULL when there is nothing structural to add. Built only at
     * report time (see tc_sem_explain), never on the assignability hot path. */
    char    *detail;
    char     general;               /* says only that the value does not fit: a message of the same rule here that names the cause replaces it */
    const void *unit;             /* the function or method whose body was being checked (tc_decl / tc_method), NULL outside one */
} tc_diag;

/* `path:line:col: code: message` and a line ending, as printed for every record. */
int tc_diag_format(const tc_diag *d, char *buf, size_t cap);

/* A report that has no record: `code: ` followed by the formatted text. */
void tc_diag_print(tc_rule rule, const char *fmt, ...);

#endif /* TC_DIAG_TABLE_H */
