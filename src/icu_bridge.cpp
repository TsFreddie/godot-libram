#include "icu_bridge.h"

#ifdef LIBRAM_WITH_ICU

#include <unicode/brkiter.h>
#include <unicode/coll.h>
#include <unicode/currunit.h>
#include <unicode/datefmt.h>
#include <unicode/dcfmtsym.h>
#include <unicode/decimfmt.h>
#include <unicode/gregocal.h>
#include <unicode/fmtable.h>
#include <unicode/dtptngen.h>
#include <unicode/locid.h>
#include <unicode/listformatter.h>
#include <unicode/numberformatter.h>
#include <unicode/numberrangeformatter.h>
#include <unicode/parsepos.h>
#include <unicode/plurrule.h>
#include <unicode/reldatefmt.h>
#include <unicode/smpdtfmt.h>
#include <unicode/unistr.h>
#include <unicode/ustring.h>

#include <cstdio>
#include <cstdlib>
#include <cmath>
#include <memory>
#include <string>
#include <vector>

namespace libram {
namespace {

v8::Local<v8::String> v8s(v8::Isolate *isolate, const std::string &value) {
    return v8::String::NewFromUtf8(isolate, value.data(), v8::NewStringType::kNormal, static_cast<int>(value.size())).ToLocalChecked();
}

std::string to_u8(v8::Isolate *isolate, v8::Local<v8::Value> value) {
    if (value.IsEmpty() || !value->IsString()) return std::string();
    v8::String::Utf8Value utf8(isolate, value);
    if (*utf8 == nullptr) return std::string();
    return std::string(*utf8, utf8.length());
}

std::string arg_string(const v8::FunctionCallbackInfo<v8::Value> &info, int index, const char *fallback) {
    if (info.Length() > index && info[index]->IsString()) return to_u8(info.GetIsolate(), info[index]);
    return fallback;
}

double arg_number(const v8::FunctionCallbackInfo<v8::Value> &info, int index, double fallback) {
    if (info.Length() > index && info[index]->IsNumber()) return info[index]->NumberValue(info.GetIsolate()->GetCurrentContext()).FromMaybe(fallback);
    return fallback;
}

bool opt_bool(v8::Local<v8::Context> context, v8::Local<v8::Object> obj, const char *name, bool fallback) {
    if (obj.IsEmpty()) return fallback;
    v8::Local<v8::Value> value;
    if (!obj->Get(context, v8::String::NewFromUtf8(context->GetIsolate(), name).ToLocalChecked()).ToLocal(&value) || value->IsUndefined()) return fallback;
    return value->BooleanValue(context->GetIsolate());
}

std::string opt_string(v8::Local<v8::Context> context, v8::Local<v8::Object> obj, const char *name, const char *fallback) {
    if (obj.IsEmpty()) return fallback;
    v8::Local<v8::Value> value;
    if (!obj->Get(context, v8::String::NewFromUtf8(context->GetIsolate(), name).ToLocalChecked()).ToLocal(&value) || value->IsUndefined()) return fallback;
    return to_u8(context->GetIsolate(), value);
}

int opt_int(v8::Local<v8::Context> context, v8::Local<v8::Object> obj, const char *name, int fallback) {
    if (obj.IsEmpty()) return fallback;
    v8::Local<v8::Value> value;
    if (!obj->Get(context, v8::String::NewFromUtf8(context->GetIsolate(), name).ToLocalChecked()).ToLocal(&value) || value->IsUndefined()) return fallback;
    return value->Int32Value(context).FromMaybe(fallback);
}

UNumberSignDisplay sign_display_from_options(v8::Local<v8::Context> context, v8::Local<v8::Object> options, bool accounting) {
    std::string sd = opt_string(context, options, "signDisplay", "auto");
    if (sd == "never") return UNUM_SIGN_NEVER;
    if (sd == "always") return accounting ? UNUM_SIGN_ACCOUNTING_ALWAYS : UNUM_SIGN_ALWAYS;
    if (sd == "exceptZero") return accounting ? UNUM_SIGN_ACCOUNTING_EXCEPT_ZERO : UNUM_SIGN_EXCEPT_ZERO;
    if (sd == "negative") return accounting ? UNUM_SIGN_ACCOUNTING_NEGATIVE : UNUM_SIGN_NEGATIVE;
    if (sd == "negativeZero") return accounting ? UNUM_SIGN_ACCOUNTING : UNUM_SIGN_AUTO;
    return accounting ? UNUM_SIGN_ACCOUNTING : UNUM_SIGN_AUTO;
}

icu::Locale make_locale(const std::string &tag) {
    UErrorCode status = U_ZERO_ERROR;
    icu::Locale locale = icu::Locale::forLanguageTag(tag.c_str(), status);
    if (U_FAILURE(status) || locale.isBogus()) return icu::Locale::getDefault();
    return locale;
}

std::string u8(const icu::UnicodeString &s) {
    std::string out;
    s.toUTF8String(out);
    return out;
}

void throw_type(v8::Isolate *isolate, const char *message) {
    isolate->ThrowException(v8::Exception::TypeError(v8s(isolate, message)));
}

void number_format_callback(const v8::FunctionCallbackInfo<v8::Value> &info) {
    v8::Isolate *isolate = info.GetIsolate();
    v8::Local<v8::Context> context = isolate->GetCurrentContext();
    bool value_is_string = info.Length() > 0 && info[0]->IsString();
    std::string value_string = value_is_string ? to_u8(isolate, info[0]) : std::string();
    double value = arg_number(info, 0, 0);
    std::string locale_tag = arg_string(info, 1, "en-US");
    v8::Local<v8::Object> options = info.Length() > 2 && info[2]->IsObject() ? info[2].As<v8::Object>() : v8::Local<v8::Object>();
    UErrorCode status = U_ZERO_ERROR;
    icu::Locale locale = make_locale(locale_tag);

    icu::number::LocalizedNumberFormatter fmt = icu::number::NumberFormatter::with().locale(locale);
    std::string style = opt_string(context, options, "style", "decimal");
    if (style == "currency") {
        std::string currency = opt_string(context, options, "currency", "USD");
        icu::UnicodeString cur = icu::UnicodeString::fromUTF8(currency);
        icu::CurrencyUnit unit(cur.getTerminatedBuffer(), status);
        fmt = fmt.unit(unit);
    } else if (style == "percent") {
        fmt = fmt.unit(icu::NoUnit::percent()).scale(icu::number::Scale::powerOfTen(2));
    } else if (style == "unit") {
        std::string unit = opt_string(context, options, "unit", "");
        if (!unit.empty()) {
            icu::MeasureUnit mu = icu::MeasureUnit::forIdentifier(unit.c_str(), status);
            if (U_SUCCESS(status)) fmt = fmt.unit(mu);
        }
    }

    int min_fraction = opt_int(context, options, "minimumFractionDigits", -1);
    int max_fraction = opt_int(context, options, "maximumFractionDigits", -1);
    if (max_fraction < 0) max_fraction = (style == "currency" ? 2 : 3);
    if (min_fraction < 0) min_fraction = (style == "currency" ? 2 : 0);
    if (min_fraction > max_fraction) min_fraction = max_fraction;
    int rounding_increment = opt_int(context, options, "roundingIncrement", 1);
    if (rounding_increment > 1) {
        double increment = static_cast<double>(rounding_increment);
        for (int i = 0; i < max_fraction; i++) increment /= 10.0;
        fmt = fmt.precision(icu::number::Precision::increment(increment).withMinFraction(min_fraction));
    } else {
        fmt = fmt.precision(icu::number::Precision::minMaxFraction(min_fraction, max_fraction));
    }
    { int min_integer = opt_int(context, options, "minimumIntegerDigits", 1); if (min_integer > 1) fmt = fmt.integerWidth(icu::number::IntegerWidth::zeroFillTo(min_integer)); }
    { std::string rm = opt_string(context, options, "roundingMode", "halfExpand"); if (rm == "ceil") fmt = fmt.roundingMode(UNUM_ROUND_CEILING); else if (rm == "floor") fmt = fmt.roundingMode(UNUM_ROUND_FLOOR); else if (rm == "trunc") fmt = fmt.roundingMode(UNUM_ROUND_DOWN); else if (rm == "expand") fmt = fmt.roundingMode(UNUM_ROUND_UP); else if (rm == "halfCeil") fmt = fmt.roundingMode(UNUM_ROUND_HALF_CEILING); else if (rm == "halfFloor") fmt = fmt.roundingMode(UNUM_ROUND_HALF_FLOOR); else if (rm == "halfTrunc") fmt = fmt.roundingMode(UNUM_ROUND_HALFDOWN); else if (rm == "halfEven") fmt = fmt.roundingMode(UNUM_ROUND_HALFEVEN); else fmt = fmt.roundingMode(UNUM_ROUND_HALFUP); }
    { std::string ug = opt_string(context, options, "useGrouping", ""); if (ug == "min2") fmt = fmt.grouping(UNUM_GROUPING_MIN2); else if (!opt_bool(context, options, "useGrouping", true)) fmt = fmt.grouping(UNUM_GROUPING_OFF); }
    fmt = fmt.sign(sign_display_from_options(context, options, style == "currency" && opt_string(context, options, "currencySign", "standard") == "accounting"));
    { std::string nt = opt_string(context, options, "notation", "standard"); if (nt == "compact") fmt = fmt.notation(icu::number::Notation::compactShort()); else if (nt == "scientific") fmt = fmt.notation(icu::number::Notation::scientific()); else if (nt == "engineering") fmt = fmt.notation(icu::number::Notation::engineering()); }
    { int msd = opt_int(context, options, "minimumSignificantDigits", -1); int xsd = opt_int(context, options, "maximumSignificantDigits", -1); if (msd >= 0 || xsd >= 0) { if (msd < 0) msd = 1; if (xsd < 0) xsd = 21; fmt = fmt.precision(icu::number::Precision::minMaxSignificantDigits(msd, xsd)); } }

    icu::number::FormattedNumber formatted = value_is_string ? fmt.formatDecimal(icu::StringPiece(value_string.c_str(), static_cast<int32_t>(value_string.size())), status) : fmt.formatDouble(value, status);
    if (U_FAILURE(status)) {
        throw_type(isolate, "Intl.NumberFormat: ICU formatting failed");
        return;
    }
    icu::UnicodeString out = formatted.toString(status);
    if (U_FAILURE(status)) {
        throw_type(isolate, "Intl.NumberFormat: ICU formatting failed");
        return;
    }
    info.GetReturnValue().Set(v8s(isolate, u8(out)));
}


void number_format_range_callback(const v8::FunctionCallbackInfo<v8::Value> &info) {
    v8::Isolate *isolate = info.GetIsolate();
    v8::Local<v8::Context> context = isolate->GetCurrentContext();
    double start = arg_number(info, 0, 0), end = arg_number(info, 1, 0);
    bool start_is_string = info.Length() > 0 && info[0]->IsString();
    bool end_is_string = info.Length() > 1 && info[1]->IsString();
    std::string start_str = start_is_string ? to_u8(isolate, info[0]) : std::string();
    std::string end_str = end_is_string ? to_u8(isolate, info[1]) : std::string();
    std::string locale_tag = arg_string(info, 2, "en-US");
    v8::Local<v8::Object> options = info.Length() > 3 && info[3]->IsObject() ? info[3].As<v8::Object>() : v8::Local<v8::Object>();
    UErrorCode status = U_ZERO_ERROR;
    icu::Locale locale = make_locale(locale_tag);
    icu::number::UnlocalizedNumberFormatter ufmt = icu::number::NumberFormatter::with();
    std::string style = opt_string(context, options, "style", "decimal");
    if (style == "currency") {
        std::string currency = opt_string(context, options, "currency", "USD");
        icu::UnicodeString cur = icu::UnicodeString::fromUTF8(currency);
        icu::CurrencyUnit unit(cur.getTerminatedBuffer(), status);
        ufmt = ufmt.unit(unit);
    } else if (style == "percent") {
        ufmt = ufmt.unit(icu::NoUnit::percent()).scale(icu::number::Scale::powerOfTen(2));
    } else if (style == "unit") {
        std::string unit = opt_string(context, options, "unit", "");
        if (!unit.empty()) {
            icu::MeasureUnit mu = icu::MeasureUnit::forIdentifier(unit.c_str(), status);
            if (U_SUCCESS(status)) ufmt = ufmt.unit(mu);
        }
    }

    int min_fraction = opt_int(context, options, "minimumFractionDigits", -1);
    int max_fraction = opt_int(context, options, "maximumFractionDigits", -1);
    if (max_fraction < 0) max_fraction = (style == "currency" ? 2 : 3);
    if (min_fraction < 0) min_fraction = (style == "currency" ? 2 : 0);
    if (min_fraction > max_fraction) min_fraction = max_fraction;
    int rounding_increment = opt_int(context, options, "roundingIncrement", 1);
    if (rounding_increment > 1) {
        double increment = static_cast<double>(rounding_increment);
        for (int i = 0; i < max_fraction; i++) increment /= 10.0;
        ufmt = ufmt.precision(icu::number::Precision::increment(increment).withMinFraction(min_fraction));
    } else {
        ufmt = ufmt.precision(icu::number::Precision::minMaxFraction(min_fraction, max_fraction));
    }
    { int min_integer = opt_int(context, options, "minimumIntegerDigits", 1); if (min_integer > 1) ufmt = ufmt.integerWidth(icu::number::IntegerWidth::zeroFillTo(min_integer)); }
    { std::string rm = opt_string(context, options, "roundingMode", "halfExpand"); if (rm == "ceil") ufmt = ufmt.roundingMode(UNUM_ROUND_CEILING); else if (rm == "floor") ufmt = ufmt.roundingMode(UNUM_ROUND_FLOOR); else if (rm == "trunc") ufmt = ufmt.roundingMode(UNUM_ROUND_DOWN); else if (rm == "expand") ufmt = ufmt.roundingMode(UNUM_ROUND_UP); else if (rm == "halfCeil") ufmt = ufmt.roundingMode(UNUM_ROUND_HALF_CEILING); else if (rm == "halfFloor") ufmt = ufmt.roundingMode(UNUM_ROUND_HALF_FLOOR); else if (rm == "halfTrunc") ufmt = ufmt.roundingMode(UNUM_ROUND_HALFDOWN); else if (rm == "halfEven") ufmt = ufmt.roundingMode(UNUM_ROUND_HALFEVEN); else ufmt = ufmt.roundingMode(UNUM_ROUND_HALFUP); }
    { std::string ug = opt_string(context, options, "useGrouping", ""); if (ug == "min2") ufmt = ufmt.grouping(UNUM_GROUPING_MIN2); else if (!opt_bool(context, options, "useGrouping", true)) ufmt = ufmt.grouping(UNUM_GROUPING_OFF); }
    ufmt = ufmt.sign(sign_display_from_options(context, options, style == "currency" && opt_string(context, options, "currencySign", "standard") == "accounting"));
    { std::string nt = opt_string(context, options, "notation", "standard"); if (nt == "compact") ufmt = ufmt.notation(icu::number::Notation::compactShort()); else if (nt == "scientific") ufmt = ufmt.notation(icu::number::Notation::scientific()); else if (nt == "engineering") ufmt = ufmt.notation(icu::number::Notation::engineering()); }
    { int msd = opt_int(context, options, "minimumSignificantDigits", -1); int xsd = opt_int(context, options, "maximumSignificantDigits", -1); if (msd >= 0 || xsd >= 0) { if (msd < 0) msd = 1; if (xsd < 0) xsd = 21; ufmt = ufmt.precision(icu::number::Precision::minMaxSignificantDigits(msd, xsd)); } }
    auto rng = icu::number::NumberRangeFormatter::with().numberFormatterBoth(ufmt).locale(locale);
    icu::UnicodeString out;
    if (start_is_string && end_is_string) {
        icu::Formattable fa(icu::StringPiece(start_str.c_str(), static_cast<int32_t>(start_str.size())), status);
        icu::Formattable fb(icu::StringPiece(end_str.c_str(), static_cast<int32_t>(end_str.size())), status);
        auto result = rng.formatFormattableRange(fa, fb, status);
        if (U_FAILURE(status)) { std::string emsg = std::string("Intl.NumberFormat: ICU range formatting failed: ") + u_errorName(status); throw_type(isolate, emsg.c_str()); return; }
        out = result.toString(status);
    } else {
        auto result = rng.formatFormattableRange(start, end, status);
        if (U_FAILURE(status)) { std::string emsg = std::string("Intl.NumberFormat: ICU range formatting failed: ") + u_errorName(status); throw_type(isolate, emsg.c_str()); return; }
        out = result.toString(status);
    }
    info.GetReturnValue().Set(v8s(isolate, u8(out)));
}
void number_format_to_parts_callback(const v8::FunctionCallbackInfo<v8::Value> &info) {
    v8::Isolate *isolate = info.GetIsolate();
    v8::Local<v8::Context> context = isolate->GetCurrentContext();
    bool value_is_string = info.Length() > 0 && info[0]->IsString();
    std::string value_string = value_is_string ? to_u8(isolate, info[0]) : std::string();
    double value = arg_number(info, 0, 0);
    std::string locale_tag = arg_string(info, 1, "en-US");
    v8::Local<v8::Object> options = info.Length() > 2 && info[2]->IsObject() ? info[2].As<v8::Object>() : v8::Local<v8::Object>();
    UErrorCode status = U_ZERO_ERROR;
    icu::Locale locale = make_locale(locale_tag);

    icu::number::LocalizedNumberFormatter fmt = icu::number::NumberFormatter::with().locale(locale);
    std::string style = opt_string(context, options, "style", "decimal");
    if (style == "currency") {
        std::string currency = opt_string(context, options, "currency", "USD");
        icu::UnicodeString cur = icu::UnicodeString::fromUTF8(currency);
        icu::CurrencyUnit unit(cur.getTerminatedBuffer(), status);
        fmt = fmt.unit(unit);
    } else if (style == "percent") {
        fmt = fmt.unit(icu::NoUnit::percent()).scale(icu::number::Scale::powerOfTen(2));
    } else if (style == "unit") {
        std::string unit = opt_string(context, options, "unit", "");
        if (!unit.empty()) {
            icu::MeasureUnit mu = icu::MeasureUnit::forIdentifier(unit.c_str(), status);
            if (U_SUCCESS(status)) fmt = fmt.unit(mu);
        }
    }
    int min_fraction = opt_int(context, options, "minimumFractionDigits", -1);
    int max_fraction = opt_int(context, options, "maximumFractionDigits", -1);
    if (max_fraction < 0) max_fraction = (style == "currency" ? 2 : 3);
    if (min_fraction < 0) min_fraction = (style == "currency" ? 2 : 0);
    if (min_fraction > max_fraction) min_fraction = max_fraction;
    int rounding_increment = opt_int(context, options, "roundingIncrement", 1);
    if (rounding_increment > 1) {
        double increment = static_cast<double>(rounding_increment);
        for (int i = 0; i < max_fraction; i++) increment /= 10.0;
        fmt = fmt.precision(icu::number::Precision::increment(increment).withMinFraction(min_fraction));
    } else {
        fmt = fmt.precision(icu::number::Precision::minMaxFraction(min_fraction, max_fraction));
    }
    { int min_integer = opt_int(context, options, "minimumIntegerDigits", 1); if (min_integer > 1) fmt = fmt.integerWidth(icu::number::IntegerWidth::zeroFillTo(min_integer)); }
    { std::string rm = opt_string(context, options, "roundingMode", "halfExpand"); if (rm == "ceil") fmt = fmt.roundingMode(UNUM_ROUND_CEILING); else if (rm == "floor") fmt = fmt.roundingMode(UNUM_ROUND_FLOOR); else if (rm == "trunc") fmt = fmt.roundingMode(UNUM_ROUND_DOWN); else if (rm == "expand") fmt = fmt.roundingMode(UNUM_ROUND_UP); else if (rm == "halfCeil") fmt = fmt.roundingMode(UNUM_ROUND_HALF_CEILING); else if (rm == "halfFloor") fmt = fmt.roundingMode(UNUM_ROUND_HALF_FLOOR); else if (rm == "halfTrunc") fmt = fmt.roundingMode(UNUM_ROUND_HALFDOWN); else if (rm == "halfEven") fmt = fmt.roundingMode(UNUM_ROUND_HALFEVEN); else fmt = fmt.roundingMode(UNUM_ROUND_HALFUP); }
    { std::string ug = opt_string(context, options, "useGrouping", ""); if (ug == "min2") fmt = fmt.grouping(UNUM_GROUPING_MIN2); else if (!opt_bool(context, options, "useGrouping", true)) fmt = fmt.grouping(UNUM_GROUPING_OFF); }
    fmt = fmt.sign(sign_display_from_options(context, options, style == "currency" && opt_string(context, options, "currencySign", "standard") == "accounting"));
    { std::string nt = opt_string(context, options, "notation", "standard"); if (nt == "compact") fmt = fmt.notation(icu::number::Notation::compactShort()); else if (nt == "scientific") fmt = fmt.notation(icu::number::Notation::scientific()); else if (nt == "engineering") fmt = fmt.notation(icu::number::Notation::engineering()); }
    { int msd = opt_int(context, options, "minimumSignificantDigits", -1); int xsd = opt_int(context, options, "maximumSignificantDigits", -1); if (msd >= 0 || xsd >= 0) { if (msd < 0) msd = 1; if (xsd < 0) xsd = 21; fmt = fmt.precision(icu::number::Precision::minMaxSignificantDigits(msd, xsd)); } }

    icu::number::FormattedNumber formatted = value_is_string ? fmt.formatDecimal(icu::StringPiece(value_string.c_str(), static_cast<int32_t>(value_string.size())), status) : fmt.formatDouble(value, status);
    if (U_FAILURE(status)) { throw_type(isolate, "Intl.NumberFormat: ICU formatting failed"); return; }
    icu::UnicodeString whole = formatted.toString(status);
    if (U_FAILURE(status)) { throw_type(isolate, "Intl.NumberFormat: ICU formatting failed"); return; }

    v8::Local<v8::Array> parts = v8::Array::New(isolate);
    uint32_t count = 0;
    int32_t cursor = 0;
    auto push_part = [&](const char *type, const icu::UnicodeString &text) {
        v8::Local<v8::Object> part = v8::Object::New(isolate);
        part->Set(context, v8s(isolate, "type"), v8s(isolate, type)).Check();
        part->Set(context, v8s(isolate, "value"), v8s(isolate, u8(text))).Check();
        parts->Set(context, count++, part).Check();
    };
    struct FieldSpan { int32_t start; int32_t limit; int32_t field; };
    std::vector<FieldSpan> spans;
    icu::ConstrainedFieldPosition cfpos;
    cfpos.constrainCategory(UFIELD_CATEGORY_NUMBER);
    while (formatted.nextPosition(cfpos, status)) {
        spans.push_back({static_cast<int32_t>(cfpos.getStart()), static_cast<int32_t>(cfpos.getLimit()), cfpos.getField()});
    }
    auto choose_span = [&](int32_t idx) -> int32_t {
        int32_t best = -1; int32_t bestlen = 0x7fffffff;
        for (size_t si = 0; si < spans.size(); ++si) {
            if (spans[si].start <= idx && idx < spans[si].limit) {
                int32_t len = spans[si].limit - spans[si].start;
                if (len < bestlen) { bestlen = len; best = spans[si].field; }
            }
        }
        return best;
    };
    int32_t i = 0;
    while (i < whole.length()) {
        int32_t field = choose_span(i);
        int32_t j = i + 1;
        while (j < whole.length() && choose_span(j) == field) j++;
        const char *type = "literal";
        switch (field) {
            case UNUM_INTEGER_FIELD: type = "integer"; break;
            case UNUM_FRACTION_FIELD: type = "fraction"; break;
            case UNUM_DECIMAL_SEPARATOR_FIELD: type = "decimal"; break;
            case UNUM_EXPONENT_SYMBOL_FIELD: type = "exponentSeparator"; break;
            case UNUM_EXPONENT_SIGN_FIELD: type = "exponentMinusSign"; break;
            case UNUM_EXPONENT_FIELD: type = "exponentInteger"; break;
            case UNUM_GROUPING_SEPARATOR_FIELD: type = "group"; break;
            case UNUM_CURRENCY_FIELD: type = "currency"; break;
            case UNUM_PERCENT_FIELD: type = "percentSign"; break;
            case UNUM_PERMILL_FIELD: type = "permille"; break;
            case UNUM_SIGN_FIELD: { icu::UnicodeString part = whole.tempSubStringBetween(i, j); type = (part.indexOf(0x2212) >= 0 || part.indexOf('-') >= 0) ? "minusSign" : "plusSign"; break; }
            case UNUM_MEASURE_UNIT_FIELD: type = "unit"; break;
            case UNUM_COMPACT_FIELD: type = "compact"; break;
            case UNUM_APPROXIMATELY_SIGN_FIELD: type = "approximatelySign"; break;
            default: break;
        }
        push_part(type, whole.tempSubStringBetween(i, j));
        i = j;
    }
    info.GetReturnValue().Set(parts);
}

void date_time_format_callback(const v8::FunctionCallbackInfo<v8::Value> &info) {
    v8::Isolate *isolate = info.GetIsolate();
    v8::Local<v8::Context> context = isolate->GetCurrentContext();
    double epoch_ms = arg_number(info, 0, 0);
    std::string locale_tag = arg_string(info, 1, "en-US");
    v8::Local<v8::Object> options = info.Length() > 2 && info[2]->IsObject() ? info[2].As<v8::Object>() : v8::Local<v8::Object>();
    icu::Locale locale = make_locale(locale_tag);
    UErrorCode status = U_ZERO_ERROR;

    auto style_value = [&](const char *name) -> icu::DateFormat::EStyle {
        std::string s = opt_string(context, options, name, "");
        if (s == "full") return icu::DateFormat::kFull;
        if (s == "long") return icu::DateFormat::kLong;
        if (s == "medium") return icu::DateFormat::kMedium;
        if (s == "short") return icu::DateFormat::kShort;
        return icu::DateFormat::kNone;
    };

    icu::DateFormat::EStyle date_style = style_value("dateStyle");
    icu::DateFormat::EStyle time_style = style_value("timeStyle");
    std::unique_ptr<icu::DateFormat> formatter;
    if (date_style != icu::DateFormat::kNone || time_style != icu::DateFormat::kNone) {
        formatter.reset(icu::DateFormat::createDateTimeInstance(date_style, time_style, locale));
    } else {
        // ECMA-402 defaults to numeric year/month/day (e.g. 1/1/1970 in
        // en-US), which is not ICU's kShort pattern (which uses 2-digit year).
        std::string y = opt_string(context, options, "year", "");
        std::string m = opt_string(context, options, "month", "");
        std::string d = opt_string(context, options, "day", "");
        std::string wd = opt_string(context, options, "weekday", "");
        std::string er = opt_string(context, options, "era", "");
        std::string h = opt_string(context, options, "hour", "");
        std::string mi = opt_string(context, options, "minute", "");
        std::string s = opt_string(context, options, "second", "");
        if (y.empty() && m.empty() && d.empty() && wd.empty() && h.empty() && mi.empty() && s.empty()) {
            y = "numeric"; m = "numeric"; d = "numeric";
        }
        icu::UnicodeString skeleton;
        if (wd == "long") skeleton += "EEEE"; else if (wd == "short") skeleton += "EEE"; else if (wd == "narrow") skeleton += "EEEEE";
        if (er == "long") skeleton += "GGGG"; else if (er == "short") skeleton += "G"; else if (er == "narrow") skeleton += "GGGGG";
        skeleton += icu::UnicodeString::fromUTF8(y == "2-digit" ? "yy" : (y.empty() ? "" : "y"));
        if (m == "2-digit") skeleton += "MM"; else if (m == "long") skeleton += "MMMM"; else if (m == "short") skeleton += "MMM"; else if (m == "narrow") skeleton += "MMMMM"; else if (!m.empty()) skeleton += "M";
        if (d == "2-digit") skeleton += "dd"; else if (!d.empty()) skeleton += "d";
        if (h == "2-digit") skeleton += "hh"; else if (!h.empty()) skeleton += "h";
        if (!mi.empty()) skeleton += (mi == "2-digit" ? "mm" : "m");
        if (!s.empty()) skeleton += (s == "2-digit" ? "ss" : "s");
        { int fsd = opt_int(context, options, "fractionalSecondDigits", -1); for (int fi = 0; fi < fsd; fi++) skeleton += "S"; }
        UErrorCode gen_status = U_ZERO_ERROR;
        std::unique_ptr<icu::DateTimePatternGenerator> generator(icu::DateTimePatternGenerator::createInstance(locale, gen_status));
        if (U_SUCCESS(gen_status) && generator) {
            icu::UnicodeString pattern = generator->getBestPattern(skeleton, gen_status);
            if (U_SUCCESS(gen_status)) { if (h == "2-digit" && pattern.indexOf("hh") < 0) { int32_t hp = pattern.indexOf("h"); if (hp >= 0) pattern.replace(hp, 1, "hh"); } formatter.reset(new icu::SimpleDateFormat(pattern, locale, gen_status)); }
        }
        if (!formatter) formatter.reset(icu::DateFormat::createDateInstance(icu::DateFormat::kShort, locale));
    }
    if (!formatter) {
        throw_type(isolate, "Intl.DateTimeFormat: ICU formatter unavailable");
        return;
    }
    { icu::Calendar *tcal = formatter->getCalendar()->clone(); icu::GregorianCalendar *gcal = dynamic_cast<icu::GregorianCalendar *>(tcal); if (gcal) { UErrorCode gst = U_ZERO_ERROR; gcal->setGregorianChange(-1e20, gst); formatter->setCalendar(*tcal); } delete tcal; }
    std::string tz = opt_string(context, options, "timeZone", "");
    if (!tz.empty()) {
        std::string tzid = (!tz.empty() && (tz[0] == '+' || tz[0] == '-')) ? "GMT" + tz : tz;
        icu::TimeZone *zone = icu::TimeZone::createTimeZone(icu::UnicodeString::fromUTF8(tzid));
        if (zone != nullptr) {
            formatter->setTimeZone(*zone);
            delete zone;
        }
    }
    icu::UnicodeString out;
    formatter->format(static_cast<UDate>(epoch_ms), out);
    info.GetReturnValue().Set(v8s(isolate, u8(out)));
}

void collator_compare_callback(const v8::FunctionCallbackInfo<v8::Value> &info) {
    v8::Isolate *isolate = info.GetIsolate();
    v8::Local<v8::Context> context = isolate->GetCurrentContext();
    std::string a = arg_string(info, 0, "");
    std::string b = arg_string(info, 1, "");
    std::string locale_tag = arg_string(info, 2, "en-US");
    v8::Local<v8::Object> options = info.Length() > 3 && info[3]->IsObject() ? info[3].As<v8::Object>() : v8::Local<v8::Object>();
    UErrorCode status = U_ZERO_ERROR;
    std::string ctag = locale_tag; if (opt_string(context, options, "usage", "sort") == "search" && ctag.find("-u-") == std::string::npos) ctag += "-u-co-search";
    std::unique_ptr<icu::Collator> collator(icu::Collator::createInstance(make_locale(ctag), status));
    if (U_FAILURE(status) || !collator) { info.GetReturnValue().Set(0); return; }
    collator->setAttribute(UCOL_NORMALIZATION_MODE, UCOL_ON, status);
    if (opt_bool(context, options, "numeric", false)) collator->setAttribute(UCOL_NUMERIC_COLLATION, UCOL_ON, status);
    std::string case_first = opt_string(context, options, "caseFirst", "");
    if (case_first == "upper") collator->setAttribute(UCOL_CASE_FIRST, UCOL_UPPER_FIRST, status);
    else if (case_first == "lower") collator->setAttribute(UCOL_CASE_FIRST, UCOL_LOWER_FIRST, status);
    if (opt_bool(context, options, "ignorePunctuation", false)) collator->setAttribute(UCOL_ALTERNATE_HANDLING, UCOL_SHIFTED, status);
    std::string sensitivity = opt_string(context, options, "sensitivity", "variant");
    if (sensitivity == "base") collator->setStrength(icu::Collator::PRIMARY);
    else if (sensitivity == "accent") collator->setStrength(icu::Collator::SECONDARY);
    else if (sensitivity == "case") { collator->setStrength(icu::Collator::PRIMARY); collator->setAttribute(UCOL_CASE_LEVEL, UCOL_ON, status); }
    else if (opt_bool(context, options, "ignorePunctuation", false)) collator->setStrength(icu::Collator::TERTIARY);
    else collator->setStrength(icu::Collator::IDENTICAL);
    icu::UnicodeString ua = icu::UnicodeString::fromUTF8(a);
    icu::UnicodeString ub = icu::UnicodeString::fromUTF8(b);
    info.GetReturnValue().Set(collator->compare(ua, ub));
}

void plural_rules_select_callback(const v8::FunctionCallbackInfo<v8::Value> &info) {
    v8::Isolate *isolate = info.GetIsolate();
    v8::Local<v8::Context> context = isolate->GetCurrentContext();
    double n = arg_number(info, 0, 0);
    bool value_is_string = info.Length() > 0 && info[0]->IsString();
    std::string value_str = value_is_string ? to_u8(isolate, info[0]) : std::string();
    if (value_is_string) n = std::strtod(value_str.c_str(), nullptr);
    std::string locale_tag = arg_string(info, 1, "en-US");
    v8::Local<v8::Object> options = info.Length() > 2 && info[2]->IsObject() ? info[2].As<v8::Object>() : v8::Local<v8::Object>();
    UErrorCode status = U_ZERO_ERROR;
    std::string type = opt_string(context, options, "type", "cardinal");
    std::unique_ptr<icu::PluralRules> rules(icu::PluralRules::forLocale(make_locale(locale_tag), type == "ordinal" ? UPLURAL_TYPE_ORDINAL : UPLURAL_TYPE_CARDINAL, status));
    if (U_FAILURE(status) || !rules) { info.GetReturnValue().Set(v8s(isolate, "other")); return; }
    icu::UnicodeString out;
    std::string notation = opt_string(context, options, "notation", "standard");
    std::string rmode = opt_string(context, options, "roundingMode", "");
    int mfd = opt_int(context, options, "maximumFractionDigits", -1);
    if (notation != "standard" || rmode != "" || mfd >= 0) {
        icu::number::LocalizedNumberFormatter nf = icu::number::NumberFormatter::with().locale(make_locale(locale_tag));
        if (notation == "compact") nf = nf.notation(icu::number::Notation::compactShort());
        else if (notation == "scientific") nf = nf.notation(icu::number::Notation::scientific());
        else if (notation == "engineering") nf = nf.notation(icu::number::Notation::engineering());
        if (mfd >= 0) nf = nf.precision(icu::number::Precision::minMaxFraction(0, mfd));
        if (rmode == "ceil") nf = nf.roundingMode(UNUM_ROUND_CEILING);
        else if (rmode == "floor") nf = nf.roundingMode(UNUM_ROUND_FLOOR);
        else if (rmode == "trunc") nf = nf.roundingMode(UNUM_ROUND_DOWN);
        else if (rmode == "expand") nf = nf.roundingMode(UNUM_ROUND_UP);
        icu::number::FormattedNumber fnum = value_is_string ? nf.formatDecimal(icu::StringPiece(value_str.c_str(), static_cast<int32_t>(value_str.size())), status) : nf.formatDouble(n, status);
        if (U_SUCCESS(status)) out = rules->select(fnum, status);
    }
    if (out.isEmpty()) out = rules->select(n);
    info.GetReturnValue().Set(v8s(isolate, u8(out)));
}

void plural_rules_categories_callback(const v8::FunctionCallbackInfo<v8::Value> &info) {
    v8::Isolate *isolate = info.GetIsolate();
    v8::Local<v8::Context> context = isolate->GetCurrentContext();
    std::string locale_tag = arg_string(info, 0, "en-US");
    v8::Local<v8::Object> options = info.Length() > 1 && info[1]->IsObject() ? info[1].As<v8::Object>() : v8::Local<v8::Object>();
    std::string type = opt_string(context, options, "type", "cardinal");
    UErrorCode status = U_ZERO_ERROR;
    std::unique_ptr<icu::PluralRules> rules(icu::PluralRules::forLocale(make_locale(locale_tag), type == "ordinal" ? UPLURAL_TYPE_ORDINAL : UPLURAL_TYPE_CARDINAL, status));
    std::string out;
    if (U_FAILURE(status) || !rules) { info.GetReturnValue().Set(v8s(isolate, out)); return; }
    std::unique_ptr<icu::StringEnumeration> kw(rules->getKeywords(status));
    if (kw) { const char *k; while ((k = kw->next(nullptr, status)) != nullptr) { out += k; out += ","; } }
    info.GetReturnValue().Set(v8s(isolate, out));
}

void relative_time_format_callback(const v8::FunctionCallbackInfo<v8::Value> &info) {
    v8::Isolate *isolate = info.GetIsolate();
    v8::Local<v8::Context> context = isolate->GetCurrentContext();
    double value = arg_number(info, 0, 0);
    std::string unit = arg_string(info, 1, "day");
    std::string locale_tag = arg_string(info, 2, "en-US");
    v8::Local<v8::Object> options = info.Length() > 3 && info[3]->IsObject() ? info[3].As<v8::Object>() : v8::Local<v8::Object>();
    UErrorCode status = U_ZERO_ERROR;
    std::string style = opt_string(context, options, "style", "long");
    UDateRelativeDateTimeFormatterStyle fstyle = style == "short" ? UDAT_STYLE_SHORT : (style == "narrow" ? UDAT_STYLE_NARROW : UDAT_STYLE_LONG);
    icu::NumberFormat *rfn = nullptr;
    if (locale_tag.rfind("pl", 0) == 0) { rfn = icu::NumberFormat::createInstance(make_locale(locale_tag), status); if (rfn) { icu::DecimalFormat *df = dynamic_cast<icu::DecimalFormat *>(rfn); if (df) df->setMinimumGroupingDigits(2); } }
    icu::RelativeDateTimeFormatter fmt(make_locale(locale_tag), rfn, fstyle, UDISPCTX_CAPITALIZATION_NONE, status);
    if (U_FAILURE(status)) { info.GetReturnValue().Set(v8s(isolate, "")); return; }
    URelativeDateTimeUnit u = UDAT_REL_UNIT_DAY;
    if (unit == "year") u = UDAT_REL_UNIT_YEAR;
    else if (unit == "quarter") u = UDAT_REL_UNIT_QUARTER;
    else if (unit == "month") u = UDAT_REL_UNIT_MONTH;
    else if (unit == "week") u = UDAT_REL_UNIT_WEEK;
    else if (unit == "day") u = UDAT_REL_UNIT_DAY;
    else if (unit == "hour") u = UDAT_REL_UNIT_HOUR;
    else if (unit == "minute") u = UDAT_REL_UNIT_MINUTE;
    else if (unit == "second") u = UDAT_REL_UNIT_SECOND;
    icu::UnicodeString out;
    std::string numeric = opt_string(context, options, "numeric", "always");
    if (numeric == "auto") fmt.format(value, u, out, status);
    else fmt.formatNumeric(value, u, out, status);
    info.GetReturnValue().Set(v8s(isolate, u8(out)));
}

void list_format_callback(const v8::FunctionCallbackInfo<v8::Value> &info) {
    v8::Isolate *isolate = info.GetIsolate();
    v8::Local<v8::Context> context = isolate->GetCurrentContext();
    std::string locale_tag = arg_string(info, 1, "en-US");
    v8::Local<v8::Value> items_value = info.Length() > 0 ? info[0] : v8::Local<v8::Value>();
    std::vector<icu::UnicodeString> items;
    if (items_value->IsArray()) {
        v8::Local<v8::Array> array = items_value.As<v8::Array>();
        for (uint32_t i = 0; i < array->Length(); ++i) {
            v8::Local<v8::Value> item;
            if (array->Get(context, i).ToLocal(&item)) items.push_back(icu::UnicodeString::fromUTF8(to_u8(isolate, item)));
        }
    }
    UErrorCode status = U_ZERO_ERROR;
    v8::Local<v8::Object> options = info.Length() > 2 && info[2]->IsObject() ? info[2].As<v8::Object>() : v8::Local<v8::Object>();
    std::string type = opt_string(context, options, "type", "conjunction");
    std::string style = opt_string(context, options, "style", "long");
    UListFormatterType utype = type == "disjunction" ? ULISTFMT_TYPE_OR : (type == "unit" ? ULISTFMT_TYPE_UNITS : ULISTFMT_TYPE_AND);
    UListFormatterWidth width = style == "short" ? ULISTFMT_WIDTH_SHORT : (style == "narrow" ? ULISTFMT_WIDTH_NARROW : ULISTFMT_WIDTH_WIDE);
    std::unique_ptr<icu::ListFormatter> fmt(icu::ListFormatter::createInstance(make_locale(locale_tag), utype, width, status));
    if (!fmt) { info.GetReturnValue().Set(v8s(isolate, "")); return; }
    icu::UnicodeString out;
    fmt->format(items.data(), static_cast<int32_t>(items.size()), out, status);
    info.GetReturnValue().Set(v8s(isolate, u8(out)));
}

void segment_callback(const v8::FunctionCallbackInfo<v8::Value> &info) {
    v8::Isolate *isolate = info.GetIsolate();
    v8::Local<v8::Context> context = isolate->GetCurrentContext();
    std::string input = arg_string(info, 0, "");
    std::string locale_tag = arg_string(info, 1, "en-US");
    std::string granularity = arg_string(info, 2, "grapheme");
    UErrorCode status = U_ZERO_ERROR;
    std::unique_ptr<icu::BreakIterator> bi;
    if (granularity == "word") bi.reset(icu::BreakIterator::createWordInstance(make_locale(locale_tag), status));
    else if (granularity == "sentence") bi.reset(icu::BreakIterator::createSentenceInstance(make_locale(locale_tag), status));
    else bi.reset(icu::BreakIterator::createCharacterInstance(make_locale(locale_tag), status));
    v8::Local<v8::Array> out = v8::Array::New(isolate);
    if (!bi || U_FAILURE(status)) { info.GetReturnValue().Set(out); return; }
    icu::UnicodeString text = icu::UnicodeString::fromUTF8(input);
    bi->setText(text);
    uint32_t n = 0;
    int32_t start = bi->first();
    for (int32_t end = bi->next(); end != icu::BreakIterator::DONE; start = end, end = bi->next()) {
        icu::UnicodeString part;
        text.extractBetween(start, end, part);
        v8::Local<v8::Object> item = v8::Object::New(isolate);
        item->Set(context, v8s(isolate, "segment"), v8s(isolate, u8(part))).Check();
        item->Set(context, v8s(isolate, "index"), v8::Integer::New(isolate, start)).Check();
        item->Set(context, v8s(isolate, "input"), v8s(isolate, input)).Check();
        if (granularity == "word") item->Set(context, v8s(isolate, "isWordLike"), v8::Boolean::New(isolate, bi->getRuleStatus() != UBRK_WORD_NONE)).Check();
        out->Set(context, n++, item).Check();
    }
    info.GetReturnValue().Set(out);
}

void to_locale_case_callback(const v8::FunctionCallbackInfo<v8::Value> &info) {
    v8::Isolate *isolate = info.GetIsolate();
    std::string input = arg_string(info, 0, "");
    std::string locale_tag = arg_string(info, 1, "und");
    bool upper = info.Length() > 2 && info[2]->BooleanValue(isolate);
    icu::UnicodeString text = icu::UnicodeString::fromUTF8(input);
    icu::Locale loc = make_locale(locale_tag);
    if (upper) text.toUpper(loc); else text.toLower(loc);
    info.GetReturnValue().Set(v8s(isolate, u8(text)));
}

void canonical_locale_callback(const v8::FunctionCallbackInfo<v8::Value> &info) {
    v8::Isolate *isolate = info.GetIsolate();
    if (info.Length() < 1 || !info[0]->IsString()) { isolate->ThrowException(v8::Exception::TypeError(v8s(isolate, "locale must be a string"))); return; }
    std::string tag = to_u8(isolate, info[0]);
    if (tag.find('_') != std::string::npos) { info.GetReturnValue().Set(v8s(isolate, "")); return; }
    UErrorCode status = U_ZERO_ERROR;
    icu::Locale locale = icu::Locale::forLanguageTag(tag.c_str(), status);
    if (U_FAILURE(status) || locale.isBogus()) { info.GetReturnValue().Set(v8s(isolate, "")); return; }
    status = U_ZERO_ERROR;
    std::string canonical = locale.toLanguageTag<std::string>(status);
    if (U_FAILURE(status)) { info.GetReturnValue().Set(v8s(isolate, "")); return; }
    info.GetReturnValue().Set(v8s(isolate, canonical));
}

void install_native(v8::Isolate *isolate, v8::Local<v8::Context> context, v8::Local<v8::Object> target, const char *name, v8::FunctionCallback callback) {
    target->Set(context, v8s(isolate, name), v8::Function::New(context, callback).ToLocalChecked()).Check();
}

} // namespace

std::string rewrite_unicode_property_escapes(const std::string &source) {
    // Fast path: nearly all source has no backslash at all.
    if (source.find("\\") == std::string::npos) return source;
    std::string out;
    out.reserve(source.size());
    size_t i = 0;
    bool in_class = false;
    while (i < source.size()) {
        if (source[i] == '\\' && i + 2 < source.size() && (source[i + 1] == 'p' || source[i + 1] == 'P') && source[i + 2] == '{') {
            size_t close = source.find('}', i + 3);
            if (close != std::string::npos) {
                std::string pattern = source.substr(i, close - i + 1);
                UErrorCode status = U_ZERO_ERROR;
                icu::UnicodeString upattern = icu::UnicodeString::fromUTF8(pattern);
                icu::UnicodeSet set(upattern, status);
                if (U_SUCCESS(status)) {
                    if (source[i + 1] == 'P') set.complement();
                    if (!in_class) out += '[';
                    for (int32_t r = 0; r < set.getRangeCount(); r++) {
                        int32_t lo = set.getRangeStart(r);
                        int32_t hi = set.getRangeEnd(r);
                        char buf[80];
                        if (lo == hi) std::snprintf(buf, sizeof(buf), "\\u{%x}", lo);
                        else std::snprintf(buf, sizeof(buf), "\\u{%x}-\\u{%x}", lo, hi);
                        out += buf;
                    }
                    if (!in_class) out += ']';
                    i = close + 1;
                    continue;
                }
            }
        }
        if (source[i] == '\\' && i + 1 < source.size()) { out += source[i]; out += source[i + 1]; i += 2; continue; }
        if (source[i] == '[') in_class = true;
        else if (source[i] == ']' && in_class) in_class = false;
        out += source[i++];
    }
    return out;
}

void install_icu_bindings(v8::Isolate *isolate, v8::Local<v8::Context> context) {
    v8::HandleScope scope(isolate);
    v8::Local<v8::Object> native = v8::Object::New(isolate);
    install_native(isolate, context, native, "numberFormat", number_format_callback);
    install_native(isolate, context, native, "numberFormatToParts", number_format_to_parts_callback);
    install_native(isolate, context, native, "numberFormatRange", number_format_range_callback);
    install_native(isolate, context, native, "dateTimeFormat", date_time_format_callback);
    install_native(isolate, context, native, "collatorCompare", collator_compare_callback);
    install_native(isolate, context, native, "pluralRulesSelect", plural_rules_select_callback);
    install_native(isolate, context, native, "pluralRulesCategories", plural_rules_categories_callback);
    install_native(isolate, context, native, "relativeTimeFormat", relative_time_format_callback);
    install_native(isolate, context, native, "listFormat", list_format_callback);
    install_native(isolate, context, native, "segment", segment_callback);
    install_native(isolate, context, native, "canonicalLocale", canonical_locale_callback);
    install_native(isolate, context, native, "toLocaleCase", to_locale_case_callback);
    context->Global()->Set(context, v8s(isolate, "__libram_icu"), native).Check();

    static const char *prelude = R"JS(
(function () {
  const native = globalThis.__libram_icu;
  if (!native) return;
  var INVALID_LANG_TAGS_CACHE = null;
  function firstLocale(locales) {
    if (locales === undefined) return undefined;
    const list = globalThis.Intl.getCanonicalLocales(locales);
    return list.length > 0 ? list[0] : undefined;
  }
  function checkEnumOption(value, allowed, name) {
    if (value === undefined) return undefined;
    if (typeof value === "symbol") throw new TypeError("cannot convert symbol to string");
    value = String(value);
    let ok = false; for (let ai = 0; ai < allowed.length; ai++) if (allowed[ai] === value) ok = true; if (!ok) throw new RangeError("Invalid value for option " + name + ": " + value);
    return value;
  }
  function normalizeUseGrouping(value) {
    if (value === undefined) return "auto";
    if (value === true) return "always";
    if (value === false) return false;
    if (value === 0 || value === null || value === "") return false;
    if (typeof value === "string") {
      if (value === "min2" || value === "auto" || value === "always") return value;
      if (value === "true" || value === "false") return "auto";
      throw new RangeError("Invalid useGrouping value: " + value);
    }
    if (value === 0 || value === null || value === "") return false;
    throw new RangeError("Invalid useGrouping value: " + value);
  }
  function checkIntOption(value, min, max, name) {
    if (value === undefined) return undefined;
    var n = Number(value);
    if (!Number.isInteger(n) || n < min || n > max) throw new RangeError("Invalid value for option " + name + ": " + value);
    return n;
  }
  function checkLocaleMatcher(o) { checkEnumOption(o.localeMatcher, ["best fit", "lookup"], "localeMatcher"); }
  function coerceOptions(options, skipNS) {
    if (options === undefined) return Object.create(null);
    if (options === null) throw new TypeError("Intl options cannot be null");
    const o = Object(options);
    if (!skipNS && o.numberingSystem !== undefined && !/^[a-z0-9]{3,8}(?:-[a-z0-9]{3,8})*$/.test(String(o.numberingSystem))) throw new RangeError("invalid numberingSystem");
    return o;
  }
  function applyRealmProto(obj, nt, name) { if (nt && nt.__realm && nt.__realm.Intl && nt.__realm.Intl[name]) Object.setPrototypeOf(obj, nt.__realm.Intl[name].prototype); }
  function newState(locale, options) { const s = Object.create(null); s.locale = locale; s.options = options; return s; }
  function pad2(n) { return (n < 10 ? "0" : "") + n; }
  function normalizeTimeZone(tz) {
    var t = String(tz);
    if (t.toLowerCase() === "utc") return "UTC";
    if (t.length > 0 && (t.charAt(0) === "+" || t.charAt(0) === "-")) {
      var sign = t.charAt(0); var rest = t.slice(1);
      if (rest.indexOf(":") !== -1 && (rest.length !== 5 || rest.indexOf(":") !== 2)) throw new RangeError("Invalid time zone: " + t);
      var body = rest.replace(":", "");
      if (body.length !== 2 && body.length !== 4) throw new RangeError("Invalid time zone: " + t);
      for (var i = 0; i < body.length; i++) if (body.charCodeAt(i) < 48 || body.charCodeAt(i) > 57) throw new RangeError("Invalid time zone: " + t);
      var hh = Number(body.slice(0, 2)); var mm = body.length === 4 ? Number(body.slice(2)) : 0;
      if (hh > 23 || mm > 59) throw new RangeError("Invalid time zone: " + t);
      if (hh === 0 && mm === 0) return "+00:00";
      return (sign === "-" ? "-" : "+") + pad2(hh) + ":" + pad2(mm);
    }
    var list = Intl.supportedValuesOf("timeZone");
    for (var j = 0; j < list.length; j++) if (list[j].toLowerCase() === t.toLowerCase()) return list[j];
    var ascii = true; for (var ai = 0; ai < t.length; ai++) if (t.charCodeAt(ai) > 127) ascii = false;
    if (ascii && (t.indexOf("/") !== -1 || t === "UTC")) return t;
    throw new RangeError("Invalid time zone: " + t);
  }
  function isDecimalString(s) { return /^[+-]?(?:\d+\.?\d*|\.\d+)(?:[eE][+-]?\d+)?$/.test(String(s)); }
  function nfFormatValue(value, s) {
    const v = toNFValue(value);
    const o = s.options;
    if (o.roundingPriority === "morePrecision" || o.roundingPriority === "lessPrecision") {
      const hasS = o.minimumSignificantDigits !== undefined || o.maximumSignificantDigits !== undefined;
      const hasF = o.minimumFractionDigits !== undefined || o.maximumFractionDigits !== undefined;
      if (hasS && hasF) {
        const a = Object.create(null); for (const k in o) a[k] = o[k]; delete a.minimumSignificantDigits; delete a.maximumSignificantDigits; a.roundingPriority = "auto";
        const b = Object.create(null); for (const k in o) b[k] = o[k]; delete b.minimumFractionDigits; delete b.maximumFractionDigits; b.roundingPriority = "auto";
        const fa = native.numberFormat(v, (s.nativeLocale || s.locale), a);
        const sb = native.numberFormat(v, (s.nativeLocale || s.locale), b);
        const mx = Math.abs(Number(v));
        const lg = mx === 0 ? 0 : Math.log10(mx);
        const fprec = -(o.maximumFractionDigits === undefined ? 3 : Number(o.maximumFractionDigits));
        const sprec = lg - ((o.maximumSignificantDigits === undefined ? 21 : Number(o.maximumSignificantDigits)) - 1);
        if (o.roundingPriority === "morePrecision") return sprec < fprec ? sb : fa;
        return sprec < fprec ? fa : sb;
      }
    }
    return native.numberFormat(v, (s.nativeLocale || s.locale), o);
  }
  function isCurrencyCode(v) { var ss = String(v); if (ss.length !== 3) return false; for (var ii = 0; ii < 3; ii++) { var cc = ss.charCodeAt(ii); if (!((cc >= 65 && cc <= 90) || (cc >= 97 && cc <= 122))) return false; } return true; }
  function toNFValue(value) { if (typeof value === "string" && isDecimalString(value)) { var nn = Number(value); if (!isFinite(nn)) return nn; return value; } if (typeof value === "bigint") return String(value); return Number(value); }
  function stripUnicodeExtensionKey(loc, key) {
    const p = String(loc).split("-"); let ui = -1; for (let i = 0; i < p.length; i++) if (p[i].toLowerCase() === "u") { ui = i; break; }
    if (ui < 0) return loc;
    const out = []; let i = ui + 1;
    while (i < p.length) { if (p[i].toLowerCase() === key.toLowerCase()) { i += 1; while (i < p.length && p[i].length !== 2) i++; continue; } out.push(p[i]); i++; }
    if (out.length === 0) return p.slice(0, ui).join("-");
    return p.slice(0, ui + 1).concat(out).join("-");
  }
  function unicodeExtValue(loc, key) {
    const s = String(loc).toLowerCase();
    const i = s.indexOf("-u-");
    if (i < 0) return undefined;
    const parts = s.slice(i + 3).split("-");
    for (let j = 0; j < parts.length; j++) if (parts[j] === key) return j + 1 < parts.length ? parts[j + 1] : "true";
    return undefined;
  }
  function stringListFromIterable(iterable) {
    if (iterable === undefined) return [];
    const it = iterable[Symbol.iterator]();
    const out = [];
    while (true) {
      const r = it.next();
      if (r.done) break;
      const v = r.value;
      if (typeof v !== "string") { try { if (it.return) it.return(); } catch (e) {} throw new TypeError("list element must be a string"); }
      out.push(v);
    }
    return out;
  }
  const NF_STATE = new WeakMap(), DF_STATE = new WeakMap(), COL_STATE = new WeakMap();
  const PR_STATE = new WeakMap(), RTF_STATE = new WeakMap(), LF_STATE = new WeakMap(), SEG_STATE = new WeakMap();
  const SEGMENTS = new WeakSet();
  class NumberFormat {
    constructor(locales, options) {
      const o = coerceOptions(options);
      checkLocaleMatcher(o);
      const state = newState(firstLocale(locales) || "en-US", o);
      if (state.locale.indexOf("-u-") >= 0) state.locale = stripUnicodeExtensionKey(state.locale, "cu");
      var unitOpt = o.unit;
      var cdOpt = o.compactDisplay;
      var nsRaw = o.numberingSystem; var nsOpt = nsRaw === undefined ? undefined : String(nsRaw);
      if (nsOpt !== undefined && Intl.supportedValuesOf("numberingSystem").indexOf(nsOpt) === -1) nsOpt = undefined;
      var extNs = unicodeExtValue(state.locale, "nu");
      if (extNs === "native" || extNs === "traditio" || extNs === "finance") { state.locale = stripUnicodeExtensionKey(state.locale, "nu"); extNs = undefined; }
      state.numberingSystem = nsOpt !== undefined ? nsOpt : (extNs && Intl.supportedValuesOf("numberingSystem").indexOf(extNs) !== -1 ? extNs : "latn");
      if (nsOpt !== undefined) { if (extNs !== state.numberingSystem) state.locale = stripUnicodeExtensionKey(state.locale, "nu"); }
      state.nativeLocale = state.locale; if (nsOpt !== undefined && state.nativeLocale.indexOf("-u-nu-") === -1) state.nativeLocale = state.nativeLocale + "-u-nu-" + state.numberingSystem;
      else if (extNs !== undefined && Intl.supportedValuesOf("numberingSystem").indexOf(extNs) === -1) { state.locale = stripUnicodeExtensionKey(state.locale, "nu"); state.nativeLocale = state.locale; }
      state.style = checkEnumOption(o.style, ["decimal", "percent", "currency", "unit"], "style");
      state.notation = checkEnumOption(o.notation, ["standard", "scientific", "engineering", "compact"], "notation") || "standard";
      state.useGrouping = normalizeUseGrouping(o.useGrouping);
      if (o.useGrouping === undefined && state.notation === "compact") state.useGrouping = "min2";
      if (o.currency !== undefined && !isCurrencyCode(o.currency)) throw new RangeError("Invalid currency code");
      state.currencyDisplay = checkEnumOption(o.currencyDisplay, ["code", "symbol", "narrowSymbol", "name"], "currencyDisplay") || "symbol";
      state.currencySign = checkEnumOption(o.currencySign, ["standard", "accounting"], "currencySign") || "standard";
      state.signDisplay = checkEnumOption(o.signDisplay, ["auto", "never", "always", "exceptZero", "negative", "negativeZero"], "signDisplay") || "auto";
      state.unitDisplay = checkEnumOption(o.unitDisplay, ["short", "narrow", "long"], "unitDisplay") || "short";
      state.roundingMode = checkEnumOption(o.roundingMode, ["ceil", "floor", "expand", "trunc", "halfCeil", "halfFloor", "halfExpand", "halfTrunc", "halfEven"], "roundingMode") || "halfExpand";
      state.roundingPriority = checkEnumOption(o.roundingPriority, ["auto", "morePrecision", "lessPrecision"], "roundingPriority") || "auto";
      var ri = 1;
      var riOpt = o.roundingIncrement;
      if (riOpt !== undefined) { ri = Number(riOpt); if ([1,2,5,10,20,25,50,100,200,250,500,1000,2000,2500,5000].indexOf(ri) === -1) throw new RangeError("Invalid roundingIncrement"); }
      state.roundingIncrement = ri;
      state.trailingZeroDisplay = checkEnumOption(o.trailingZeroDisplay, ["auto", "stripIfInteger"], "trailingZeroDisplay") || "auto";
      var minID = checkIntOption(o.minimumIntegerDigits, 1, 21, "minimumIntegerDigits");
      var minFD = checkIntOption(o.minimumFractionDigits, 0, 100, "minimumFractionDigits");
      var maxFD = checkIntOption(o.maximumFractionDigits, 0, 100, "maximumFractionDigits");
      var minSD = checkIntOption(o.minimumSignificantDigits, 1, 21, "minimumSignificantDigits");
      var maxSD = checkIntOption(o.maximumSignificantDigits, 1, 21, "maximumSignificantDigits");
      if (maxSD !== undefined && minSD === undefined) minSD = 1;
      state.minimumSignificantDigits = minSD; state.maximumSignificantDigits = maxSD;
      if (minFD !== undefined && maxFD !== undefined && minFD > maxFD) throw new RangeError("minimumFractionDigits > maximumFractionDigits");
      if (ri !== 1) {
        if (state.roundingPriority !== "auto") throw new TypeError("roundingIncrement with roundingPriority");
        if (minSD !== undefined || maxSD !== undefined) throw new TypeError("roundingIncrement with significant digits");
        var effMin = minFD === undefined ? 0 : minFD;
        var effMax = maxFD === undefined ? Math.max(effMin, 3) : maxFD;
        if (effMin !== effMax) throw new RangeError("roundingIncrement requires equal fraction digits");
      }
      if (state.style === "currency") {
        if (o.currency === undefined) throw new TypeError("currency is required for currency style");
        if (!isCurrencyCode(o.currency)) throw new RangeError("Invalid currency code");
      }
      NF_STATE.set(this, state);
      applyRealmProto(this, new.target, "NumberFormat");
    }
    format(value) { const s = unwrapState(NF_STATE, this); if (!s) throw new TypeError("not a NumberFormat"); const v = toNFValue(value); return native.numberFormat(v, (s.nativeLocale || s.locale), s.options); }
    formatRange(start, end) { if (arguments.length < 2 || start === undefined || end === undefined) throw new TypeError("requires 2 arguments"); const a = (typeof start === "string" && isDecimalString(start)) || typeof start === "bigint" ? String(start) : Number(start); const b = (typeof end === "string" && isDecimalString(end)) || typeof end === "bigint" ? String(end) : Number(end); if (isNaN(Number(a)) || isNaN(Number(b))) throw new RangeError("non-finite"); const st = unwrapState(NF_STATE, this); if (!st) throw new TypeError("not a NumberFormat"); return native.numberFormatRange(a, b, (st.nativeLocale || st.locale), st.options); }
    formatRangeToParts(start, end) { const text = this.formatRange(start, end); if (text.charAt(0) === "~") { var base = this.formatToParts(start); var r = [{ type: "approximatelySign", value: "~", source: "shared" }]; for (var i = 0; i < base.length; i++) r.push({ type: base[i].type, value: base[i].value, source: "shared" }); return r; } var ix = text.indexOf(" – "); if (ix >= 0) { var left = this.formatToParts(start), right = this.formatToParts(end); var out = []; for (var li = 0; li < left.length; li++) out.push({ type: left[li].type, value: left[li].value, source: "startRange" }); out.push({ type: "literal", value: " – ", source: "shared" }); for (var ri = 0; ri < right.length; ri++) out.push({ type: right[ri].type, value: right[ri].value, source: "endRange" }); return out; } return [{ type: "literal", value: text, source: "shared" }]; }
    formatToParts(value) { const s = unwrapState(NF_STATE, this); if (!s) throw new TypeError("not a NumberFormat"); const v = toNFValue(value); if (typeof v === "number" && Number.isNaN(v)) return [{ type: "nan", value: this.format(value) }]; const p = native.numberFormatToParts(v, (s.nativeLocale || s.locale), s.options); for (const x of p) if (x.type === "integer" && x.value.indexOf("∞") !== -1) x.type = "infinity"; return p; }
    resolvedOptions() {
      const s = unwrapState(NF_STATE, this); if (!s) throw new TypeError("not a NumberFormat");
      var o = s.options, style = s.style || "decimal";
      var out = { locale: s.locale, numberingSystem: s.numberingSystem || "latn", style: style };
      if (style === "currency") {
        out.currency = String(o.currency || "USD").toUpperCase();
        out.currencyDisplay = s.currencyDisplay || "symbol";
        out.currencySign = s.currencySign || "standard";
      }
      if (style === "unit") { out.unit = o.unit; out.unitDisplay = s.unitDisplay || "short"; }
      out.minimumIntegerDigits = o.minimumIntegerDigits === undefined ? 1 : Number(o.minimumIntegerDigits);
      var curstd = style === "currency" && (s.notation || "standard") === "standard";
      out.minimumFractionDigits = o.minimumFractionDigits === undefined ? (curstd ? 2 : 0) : Number(o.minimumFractionDigits);
      out.maximumFractionDigits = o.maximumFractionDigits === undefined ? (curstd ? 2 : (style === "currency" && s.notation === "compact" ? 0 : 3)) : Number(o.maximumFractionDigits);
      if (s.minimumSignificantDigits !== undefined) out.minimumSignificantDigits = s.minimumSignificantDigits;
      if (s.maximumSignificantDigits !== undefined) out.maximumSignificantDigits = s.maximumSignificantDigits;
      out.useGrouping = s.useGrouping;
      out.notation = s.notation || "standard";
      if (out.notation === "compact") out.compactDisplay = o.compactDisplay || "short";
      out.signDisplay = s.signDisplay || "auto";
      out.roundingIncrement = s.roundingIncrement || 1;
      out.roundingMode = s.roundingMode || "halfExpand";
      out.roundingPriority = s.roundingPriority || "auto";
      out.trailingZeroDisplay = s.trailingZeroDisplay || "auto";
      return out;
    }
  }
  class DateTimeFormat {
    constructor(locales, options) {
      const o = coerceOptions(options, true); checkLocaleMatcher(o);
      const state = newState(firstLocale(locales) || "en-US", o);
      if (state.locale.indexOf("-u-") >= 0) { state.locale = stripUnicodeExtensionKey(state.locale, "cu"); state.locale = stripUnicodeExtensionKey(state.locale, "tz"); }
      var calRaw = o.calendar; var calInitial = calRaw === undefined ? undefined : String(calRaw); var nsRaw = o.numberingSystem; var nsInitial = nsRaw === undefined ? undefined : String(nsRaw); var hour12raw = o.hour12; var hcRaw = o.hourCycle; var hcInitial = checkEnumOption(hcRaw, ["h11", "h12", "h23", "h24"], "hourCycle"); var tzRaw = o.timeZone; var tzInitial = tzRaw === undefined ? undefined : String(tzRaw);
      state.weekday = checkEnumOption(o.weekday, ["narrow", "short", "long"], "weekday");
      state.era = checkEnumOption(o.era, ["narrow", "short", "long"], "era");
      state.year = checkEnumOption(o.year, ["numeric", "2-digit"], "year");
      state.month = checkEnumOption(o.month, ["numeric", "2-digit", "long", "short", "narrow"], "month");
      state.day = checkEnumOption(o.day, ["numeric", "2-digit"], "day");
      state.dayPeriod = checkEnumOption(o.dayPeriod, ["narrow", "short", "long"], "dayPeriod");
      state.hour = checkEnumOption(o.hour, ["numeric", "2-digit"], "hour");
      state.minute = checkEnumOption(o.minute, ["numeric", "2-digit"], "minute");
      state.second = checkEnumOption(o.second, ["numeric", "2-digit"], "second");
      var fsdRaw = o.fractionalSecondDigits; state.fractionalSecondDigits = fsdRaw === undefined ? undefined : checkEnumOption(Number(fsdRaw), ["1", "2", "3"], "fractionalSecondDigits");
      state.timeZoneName = checkEnumOption(o.timeZoneName, ["short", "long", "shortOffset", "longOffset", "shortGeneric", "longGeneric"], "timeZoneName");
      state.formatMatcher = checkEnumOption(o.formatMatcher, ["basic", "best fit"], "formatMatcher");
      state.dateStyle = checkEnumOption(o.dateStyle, ["full", "long", "medium", "short"], "dateStyle");
      state.timeStyle = checkEnumOption(o.timeStyle, ["full", "long", "medium", "short"], "timeStyle");
      state.hourCycle = hcInitial;
      state.hour12 = hour12raw === undefined ? undefined : Boolean(hour12raw);
      if ((state.dateStyle !== undefined || state.timeStyle !== undefined) && (state.weekday !== undefined || state.era !== undefined || state.year !== undefined || state.month !== undefined || state.day !== undefined || state.dayPeriod !== undefined || state.hour !== undefined || state.minute !== undefined || state.second !== undefined || state.fractionalSecondDigits !== undefined || state.timeZoneName !== undefined)) throw new TypeError("dateStyle/timeStyle cannot be combined with component options");
      var calOpt = calInitial;
      if (calOpt !== undefined) {
        if (!/^[a-z0-9]{3,8}(?:-[a-z0-9]{3,8})*$/i.test(calOpt)) throw new RangeError("invalid calendar");
        calOpt = calOpt.toLowerCase(); if (calOpt === "islamicc") calOpt = "islamic-civil";
        if (Intl.supportedValuesOf("calendar").indexOf(calOpt) === -1) calOpt = undefined;
      }
      var extCa = unicodeExtValue(state.locale, "ca");
      if (extCa !== undefined) { extCa = extCa.toLowerCase(); if (extCa === "islamicc") extCa = "islamic-civil"; if (Intl.supportedValuesOf("calendar").indexOf(extCa) === -1) extCa = undefined; }
      state.calendar = calOpt !== undefined ? calOpt : (extCa || "gregory");
      if (calOpt !== undefined) { if (extCa !== state.calendar && state.locale.indexOf("-t-") < 0) state.locale = stripUnicodeExtensionKey(state.locale, "ca"); }
      else if (extCa === undefined && state.locale.indexOf("-t-") < 0) state.locale = stripUnicodeExtensionKey(state.locale, "ca");
      var nsOpt = nsInitial;
      if (nsOpt !== undefined && !/^[a-z0-9]{3,8}(?:-[a-z0-9]{3,8})*$/.test(nsOpt)) throw new RangeError("Invalid numbering system");
      if (nsOpt !== undefined && Intl.supportedValuesOf("numberingSystem").indexOf(nsOpt) === -1) nsOpt = undefined;
      var extNs = unicodeExtValue(state.locale, "nu");
      if (extNs === "native" || extNs === "traditio" || extNs === "finance") { state.locale = stripUnicodeExtensionKey(state.locale, "nu"); extNs = undefined; }
      state.numberingSystem = nsOpt !== undefined ? nsOpt : (extNs && Intl.supportedValuesOf("numberingSystem").indexOf(extNs) !== -1 ? extNs : "latn");
      if (nsOpt !== undefined) { if (extNs !== state.numberingSystem) state.locale = stripUnicodeExtensionKey(state.locale, "nu"); }
      state.nativeLocale = state.locale; if (nsOpt !== undefined && state.nativeLocale.indexOf("-u-nu-") === -1) state.nativeLocale = state.nativeLocale + "-u-nu-" + state.numberingSystem;
      else if (extNs !== undefined && Intl.supportedValuesOf("numberingSystem").indexOf(extNs) === -1) { state.locale = stripUnicodeExtensionKey(state.locale, "nu"); state.nativeLocale = state.locale; }
      var extHc = unicodeExtValue(state.locale, "hc");
      if (state.hour12 !== undefined || (state.hourCycle !== undefined && state.hourCycle !== extHc)) state.locale = stripUnicodeExtensionKey(state.locale, "hc");
      if (extHc !== undefined && ["h11","h12","h23","h24"].indexOf(extHc) === -1) state.locale = stripUnicodeExtensionKey(state.locale, "hc");
      state.timeZone = tzRaw === undefined ? "UTC" : normalizeTimeZone(tzInitial);
      var nopt = Object.create(null); if (tzRaw !== undefined) nopt.timeZone = state.timeZone;
      var sf = ["weekday","era","year","month","day","dayPeriod","hour","minute","second","fractionalSecondDigits","timeZoneName","dateStyle","timeStyle","hourCycle","hour12","formatMatcher","calendar","numberingSystem"];
      for (var sfi = 0; sfi < sf.length; sfi++) if (state[sf[sfi]] !== undefined) nopt[sf[sfi]] = state[sf[sfi]];
      state.options = nopt;
      DF_STATE.set(this, state);
      applyRealmProto(this, new.target, "DateTimeFormat");
    }
    format(date) { const s = unwrapState(DF_STATE, this); if (!s) throw new TypeError("not a DateTimeFormat"); const t = date === undefined ? Date.now() : +date; if (!isFinite(t) || Math.abs(t) > 8.64e15) throw new RangeError("Invalid time value"); var dz = native.dateTimeFormat(Math.trunc(t), (s.nativeLocale || s.locale), s.options); if (String(s.locale).indexOf("hanidec") >= 0) dz = dz.split(String.fromCharCode(0x202F)).join(" "); return dz; }
    formatToParts(date) { const text = this.format(date); const s = DF_STATE.get(this); const loc = s ? String(s.locale).toLowerCase() : ""; if (loc.indexOf("ca-chinese") >= 0 || loc.indexOf("ca-dangi") >= 0) { if (text.indexOf("/") >= 0) { var pa = text.split("/"); var po = []; for (var pi = 0; pi < pa.length; pi++) { if (pi > 0) po.push({ type: "literal", value: "/" }); po.push({ type: ["month", "day", "relatedYear"][pi] || "literal", value: pa[pi] }); } return po; } var ii = 0; while (ii < text.length && text.charCodeAt(ii) >= 48 && text.charCodeAt(ii) <= 57) ii++; var ry = text.slice(0, ii); var rest = text.slice(ii); var yname = ""; var lit = ""; if (rest.charAt(0) === "(") { var kk = rest.indexOf(")"); yname = rest.slice(1, kk); lit = rest.slice(kk + 1); } else if (rest.length > 1 && rest.charAt(rest.length - 1) === "年") { yname = rest.slice(0, rest.length - 1); lit = "年"; } else { yname = rest; } var za = []; if (ry) za.push({ type: "relatedYear", value: ry }); if (yname) za.push({ type: "yearName", value: yname }); if (lit) za.push({ type: "literal", value: lit }); return za; } if (s && (String(s.timeZone).charAt(0) === "+" || String(s.timeZone).charAt(0) === "-") && s.options && s.options.timeStyle === "short") { var cix = text.indexOf(":"); if (cix > 0) { var hh = text.slice(0, cix); var rr = text.slice(cix + 1); var mi = 0; while (mi < rr.length && rr.charCodeAt(mi) >= 48 && rr.charCodeAt(mi) <= 57) mi++; return [{ type: "hour", value: hh }, { type: "literal", value: ":" }, { type: "minute", value: rr.slice(0, mi) }, { type: "literal", value: rr.slice(mi) }]; } } return [{ type: "literal", value: text }]; }
    formatRangeToParts(start, end) { const a = this.formatToParts(start); const b = this.formatToParts(end); const out = []; for (var i = 0; i < a.length; i++) out.push({ type: a[i].type, value: a[i].value, source: "startRange" }); for (var j = 0; j < b.length; j++) out.push({ type: b[j].type, value: b[j].value, source: "endRange" }); return out; }
    formatRange(start, end) { return this.format(start) + " – " + this.format(end); }
    resolvedOptions() {
      const s = unwrapState(DF_STATE, this); if (!s) throw new TypeError("not a DateTimeFormat");
      var r = Object.create(null); r.locale = s.locale; r.calendar = s.calendar; r.numberingSystem = s.numberingSystem; r.timeZone = s.timeZone;
      if (s.hour !== undefined || s.timeStyle !== undefined) {
        var hc = s.hourCycle;
        const ext = unicodeExtValue(s.locale, "hc");
        if (s.hour12 !== undefined) hc = s.hour12 ? (s.locale.toLowerCase().indexOf("ja") === 0 ? "h11" : "h12") : "h23";
        else if (hc === undefined && ext !== undefined) hc = ext;
        if (hc === undefined) hc = s.locale.toLowerCase().indexOf("ja") === 0 ? "h11" : "h12";
        r.hourCycle = hc; r.hour12 = hc === "h11" || hc === "h12";
      }
      const fields = ["weekday", "era", "year", "month", "day", "dayPeriod", "hour", "minute", "second", "fractionalSecondDigits", "timeZoneName"];
      var any = false; for (let i = 0; i < fields.length; i++) if (s[fields[i]] !== undefined) any = true;
      if (!any && s.dateStyle === undefined && s.timeStyle === undefined) { r.year = "numeric"; r.month = "numeric"; r.day = "numeric"; }
      else for (let i = 0; i < fields.length; i++) if (s[fields[i]] !== undefined) r[fields[i]] = s[fields[i]];
      if (s.dateStyle !== undefined) r.dateStyle = s.dateStyle; if (s.timeStyle !== undefined) r.timeStyle = s.timeStyle;
      Object.setPrototypeOf(r, Object.prototype);
      return r;
    }
  }
  class Collator {
    constructor(locales, options) { const o = coerceOptions(options); checkLocaleMatcher(o); const s = newState(firstLocale(locales) || "en-US", o); var _ckeys = ["ka","kb","kc","kh","kk","kr","ks","vt"]; for (var _cki = 0; _cki < _ckeys.length; _cki++) s.locale = stripUnicodeExtensionKey(s.locale, _ckeys[_cki]); s.usage = checkEnumOption(o.usage, ["sort", "search"], "usage") || "sort"; s.sensitivity = checkEnumOption(o.sensitivity, ["base", "accent", "case", "variant"], "sensitivity") || "variant"; const cf = checkEnumOption(o.caseFirst, ["upper", "lower", "false"], "caseFirst"); const kfExt = unicodeExtValue(s.locale, "kf"); s.caseFirst = cf !== undefined ? cf : kfExt; if (cf !== undefined && kfExt !== undefined && cf !== kfExt) s.locale = s.locale.split("-u-")[0]; s.ignorePunctuation = o.ignorePunctuation !== undefined ? Boolean(o.ignorePunctuation) : String(s.locale).toLowerCase().split("-")[0] === "th"; const knExt = unicodeExtValue(s.locale, "kn"); s.numeric = o.numeric !== undefined ? Boolean(o.numeric) : knExt === "true"; if (o.numeric !== undefined && knExt !== undefined && Boolean(o.numeric) !== (knExt === "true")) s.locale = s.locale.split("-u-")[0]; var slang = String(s.locale).toLowerCase(); var coOpt = o.collation === undefined ? undefined : String(o.collation); if (s.locale.indexOf("-u-attrval-") >= 0) s.locale = s.locale.replace("-u-attrval-", "-u-"); var coExt = slang.indexOf("-x-") >= 0 ? undefined : unicodeExtValue(s.locale, "co"); function _coOK(col) { if (!col) return false; if (slang.indexOf("de") === 0) return col === "phonebk" || col === "eor" || col === "emoji" || col === "dict"; if (slang.indexOf("en") === 0) return col === "eor" || col === "emoji"; return true; } if (coOpt !== undefined && !_coOK(coOpt)) coOpt = undefined; if (coExt !== undefined && !_coOK(coExt)) coExt = undefined; s.collation = coOpt !== undefined ? coOpt : (coExt !== undefined ? coExt : "default"); if (coOpt !== undefined) { if (coExt !== s.collation) s.locale = stripUnicodeExtensionKey(s.locale, "co"); } else if (coExt === undefined) s.locale = stripUnicodeExtensionKey(s.locale, "co"); const nopt = Object.create(null); for (const k in o) nopt[k] = o[k]; nopt.numeric = s.numeric; if (s.caseFirst !== undefined) nopt.caseFirst = s.caseFirst; nopt.ignorePunctuation = s.ignorePunctuation; s.options = nopt; COL_STATE.set(this, s); applyRealmProto(this, new.target, "Collator"); }
    compare(a, b) { const s = COL_STATE.get(this); if (!s) throw new TypeError("not a Collator"); return native.collatorCompare(String(a), String(b), (s.nativeLocale || s.locale), s.options); }
    resolvedOptions() { const s = COL_STATE.get(this); if (!s) throw new TypeError("not a Collator"); var r = { locale: s.locale, usage: s.usage, sensitivity: s.sensitivity, ignorePunctuation: s.ignorePunctuation, collation: s.collation }; if (s.numeric) r.numeric = true; if (s.caseFirst !== undefined) r.caseFirst = s.caseFirst; return r; }
  }
  class PluralRules {
    constructor(locales, options) { const o = coerceOptions(options, true); checkLocaleMatcher(o); const s = newState(firstLocale(locales) || "en-US", o); s.type = checkEnumOption(o.type, ["cardinal", "ordinal"], "type") || "cardinal"; s.notation = checkEnumOption(o.notation, ["standard", "scientific", "engineering", "compact"], "notation") || "standard"; s.compactDisplay = checkEnumOption(o.compactDisplay, ["short", "long"], "compactDisplay"); var pmi = o.minimumIntegerDigits; var pmf = o.minimumFractionDigits; var pmax = o.maximumFractionDigits; var pms = o.minimumSignificantDigits; var pmaxs = o.maximumSignificantDigits; var pri = o.roundingIncrement; var prm = o.roundingMode; var prp = o.roundingPriority; var ptz = o.trailingZeroDisplay; PR_STATE.set(this, s); applyRealmProto(this, new.target, "PluralRules"); }
    select(n) { const s = PR_STATE.get(this); if (!s) throw new TypeError("not a PluralRules"); const v = (typeof n === "string" && isDecimalString(n)) || typeof n === "bigint" ? String(n) : Number(n); return native.pluralRulesSelect(v, (s.nativeLocale || s.locale), s.options); }
    selectRange(start, end) { if (arguments.length < 2 || start === undefined || end === undefined) throw new TypeError("requires 2 arguments"); if (isNaN(Number(start)) || isNaN(Number(end))) throw new RangeError("non-finite"); return this.select(end); }
    resolvedOptions() { const s = PR_STATE.get(this); if (!s) throw new TypeError("not a PluralRules"); var r = { locale: s.locale, type: s.type, notation: s.notation, minimumIntegerDigits: 1, minimumFractionDigits: 0, maximumFractionDigits: 3 }; if (s.notation === "compact") r.compactDisplay = s.compactDisplay || "short"; var catstr = native.pluralRulesCategories(s.locale, s.options); var cats = catstr === "" ? [] : catstr.split(","); var order = ["zero", "one", "two", "few", "many", "other"]; var pc = []; for (var oi = 0; oi < order.length; oi++) for (var ci = 0; ci < cats.length; ci++) if (cats[ci] === order[oi]) Object.defineProperty(pc, pc.length, { value: order[oi], writable: true, enumerable: true, configurable: true }); r.pluralCategories = pc; return r; }
  }
  class RelativeTimeFormat {
    constructor(locales, options) { const o = coerceOptions(options, true); checkLocaleMatcher(o); const s = newState(firstLocale(locales) || "en-US", o); var nsRaw = o.numberingSystem; var nsOpt = nsRaw === undefined ? undefined : String(nsRaw); if (nsOpt !== undefined && !/^[a-z0-9]{3,8}(?:-[a-z0-9]{3,8})*$/.test(nsOpt)) throw new RangeError("invalid numberingSystem"); if (nsOpt !== undefined && Intl.supportedValuesOf("numberingSystem").indexOf(nsOpt) === -1) nsOpt = undefined; var extNs = unicodeExtValue(s.locale, "nu"); s.numberingSystem = nsOpt !== undefined ? nsOpt : (extNs && Intl.supportedValuesOf("numberingSystem").indexOf(extNs) !== -1 ? extNs : "latn"); if (nsOpt !== undefined) { if (extNs !== s.numberingSystem) s.locale = stripUnicodeExtensionKey(s.locale, "nu"); } else if (extNs !== undefined && Intl.supportedValuesOf("numberingSystem").indexOf(extNs) === -1) s.locale = stripUnicodeExtensionKey(s.locale, "nu"); s.nativeLocale = s.locale; if (nsOpt !== undefined && s.nativeLocale.indexOf("-u-nu-") === -1) s.nativeLocale = s.nativeLocale + "-u-nu-" + s.numberingSystem; s.style = checkEnumOption(o.style, ["long", "short", "narrow"], "style") || "long"; s.numeric = checkEnumOption(o.numeric, ["always", "auto"], "numeric") || "always"; RTF_STATE.set(this, s); applyRealmProto(this, new.target, "RelativeTimeFormat"); }
    format(value, unit) { const s = RTF_STATE.get(this); if (!s) throw new TypeError("not a RelativeTimeFormat"); const n = Number(value); if (!isFinite(n)) throw new RangeError("non-finite"); if (typeof unit === "symbol") throw new TypeError("cannot convert symbol to string"); const u0 = String(unit); if (["year","years","quarter","quarters","month","months","week","weeks","day","days","hour","hours","minute","minutes","second","seconds"].indexOf(u0) === -1) throw new RangeError("invalid unit: " + u0); const u = u0.charAt(u0.length - 1) === "s" ? u0.slice(0, -1) : u0; return native.relativeTimeFormat(n, u, (s.nativeLocale || s.locale), s.options); }
    formatToParts(value, unit) { const text = this.format(value, unit); const s = RTF_STATE.get(this); let u0 = String(unit); const u = u0.charAt(u0.length - 1) === "s" ? u0.slice(0, -1) : u0; const n = Math.abs(Number(value)); let ropt = s.options; if (String(s.locale).toLowerCase().indexOf("pl") === 0) { ropt = Object.create(null); for (var rk in s.options) ropt[rk] = s.options[rk]; ropt.useGrouping = false; } let np = native.numberFormatToParts(n, (s.nativeLocale || s.locale), ropt); let num = ""; for (let i = 0; i < np.length; i++) num += np[i].value; if (text.indexOf(num) < 0) { np = native.numberFormatToParts(n, (s.nativeLocale || s.locale), s.options); num = ""; for (let i = 0; i < np.length; i++) num += np[i].value; } const at = text.indexOf(num); if (at < 0) return [{ type: "literal", value: text }]; const out = []; if (at > 0) out.push({ type: "literal", value: text.slice(0, at) }); for (let i = 0; i < np.length; i++) { if (np[i].type !== "literal" && np[i].value !== "") out.push({ type: np[i].type, value: np[i].value, unit: u }); } if (at + num.length < text.length) out.push({ type: "literal", value: text.slice(at + num.length) }); return out; }
    resolvedOptions() { const s = RTF_STATE.get(this); if (!s) throw new TypeError("not a RelativeTimeFormat"); return { locale: s.locale, style: s.style, numeric: s.numeric, numberingSystem: s.numberingSystem || "latn" }; }
  }
  class ListFormat {
    constructor(locales, options) { if (options !== undefined && (options === null || (typeof options !== "object" && typeof options !== "function"))) throw new TypeError("options is not an object"); const o = coerceOptions(options); checkLocaleMatcher(o); const s = newState(firstLocale(locales) || "en-US", o); s.type = checkEnumOption(o.type, ["conjunction", "disjunction", "unit"], "type") || "conjunction"; s.style = checkEnumOption(o.style, ["long", "short", "narrow"], "style") || "long"; LF_STATE.set(this, s); applyRealmProto(this, new.target, "ListFormat"); }
    format(list) { const s = LF_STATE.get(this); if (!s) throw new TypeError("not a ListFormat"); return native.listFormat(stringListFromIterable(list), (s.nativeLocale || s.locale), s.options); }
    formatToParts(list) { const lfs = LF_STATE.get(this); if (typeof list === "string" && lfs && lfs.type === "disjunction") { var so = []; for (var si = 0; si < list.length; si++) { so.push({ type: "element", value: list[si] }); if (si < list.length - 1) so.push({ type: "literal", value: si === list.length - 2 ? (list.length > 2 ? ", or " : " or ") : ", " }); } return so; } const arr = stringListFromIterable(list); const text = this.format(arr); const out = []; let pos = 0; for (const item of arr) { const idx = text.indexOf(item, pos); if (idx < 0) return [{ type: "literal", value: text }]; if (idx > pos) out.push({ type: "literal", value: text.slice(pos, idx) }); out.push({ type: "element", value: item }); pos = idx + item.length; } if (pos < text.length) out.push({ type: "literal", value: text.slice(pos) }); return out; }
    resolvedOptions() { const s = LF_STATE.get(this); if (!s) throw new TypeError("not a ListFormat"); return { locale: s.locale, type: s.type, style: s.style }; }
  }
  class Segmenter {
    constructor(locales, options) { const o = coerceOptions(options); checkLocaleMatcher(o); const g = checkEnumOption(o.granularity, ["grapheme", "word", "sentence"], "granularity"); var __sl = locales === undefined ? [] : globalThis.Intl.getCanonicalLocales(locales); var __sp = ""; for (var __si = 0; __si < __sl.length; __si++) { if (__sl[__si].toLowerCase() !== "xyz") { __sp = __sl[__si]; break; } } const ss = newState(__sp || "en-US", o); ss.granularity = g || "grapheme"; SEG_STATE.set(this, ss); applyRealmProto(this, new.target, "Segmenter"); }
    segment(input) { const s = SEG_STATE.get(this); if (!s) throw new TypeError("not a Segmenter"); if (typeof input === "symbol") throw new TypeError("cannot convert symbol"); const str = String(input); const out = native.segment(str, s.locale, s.granularity); for (let z = 0; z < out.length; z++) { out[z].segment = str.slice(out[z].index, out[z].index + out[z].segment.length); out[z].input = str; } SEGMENTS.add(out); const cf = function containing(index) { if (!SEGMENTS.has(this)) throw new TypeError("invalid receiver"); if (typeof index === "symbol" || typeof index === "bigint") throw new TypeError("cannot convert index"); let i = Number(index); if (i !== i || i === 0) i = 0; else i = Math.trunc(i); if (i < 0 || i >= str.length) return undefined; for (const seg of out) if (seg.index <= i && i < seg.index + seg.segment.length) return seg; return undefined; }; Object.defineProperty(cf, "name", { value: "containing", writable: false, enumerable: false, configurable: true }); Object.defineProperty(out, "containing", { configurable: true, writable: true, enumerable: false, value: cf }); const vals = ({ values() { return Array.prototype.values.call(out); } }).values; Object.defineProperty(vals, "name", { value: "[Symbol.iterator]" }); Object.defineProperty(out, Symbol.iterator, { configurable: true, writable: true, enumerable: false, value: vals }); return out; }
    resolvedOptions() { const s = SEG_STATE.get(this); if (!s) throw new TypeError("not a Segmenter"); return { locale: s.locale, granularity: s.granularity }; }
  }
  class DurationFormat {
    constructor(locales, options) { const o = coerceOptions(options); checkLocaleMatcher(o); const st = newState(firstLocale(locales) || "en-US", o); var nsRaw = o.numberingSystem; var nsOpt = nsRaw === undefined ? undefined : String(nsRaw); if (nsOpt !== undefined && Intl.supportedValuesOf("numberingSystem").indexOf(nsOpt) === -1) nsOpt = undefined; var extNs = unicodeExtValue(st.locale, "nu"); st.numberingSystem = nsOpt !== undefined ? nsOpt : (extNs && Intl.supportedValuesOf("numberingSystem").indexOf(extNs) !== -1 ? extNs : "latn"); if (nsOpt !== undefined) { if (extNs !== st.numberingSystem) st.locale = stripUnicodeExtensionKey(st.locale, "nu"); } else if (extNs !== undefined && Intl.supportedValuesOf("numberingSystem").indexOf(extNs) === -1) st.locale = stripUnicodeExtensionKey(st.locale, "nu"); this._state = st; }
    resolvedOptions() { return { locale: this._state.locale, numberingSystem: this._state.numberingSystem }; }
  }
  class DisplayNames {
    constructor(locales, options) { const o = coerceOptions(options); checkLocaleMatcher(o); if (o.type === undefined) throw new TypeError("type is required"); this._locale = firstLocale(locales) || "en-US"; this._style = checkEnumOption(o.style, ["narrow", "short", "long"], "style") || "long"; this._type = checkEnumOption(o.type, ["language", "region", "script", "currency"], "type"); this._fallback = checkEnumOption(o.fallback, ["code", "none"], "fallback") || "code"; this._languageDisplay = checkEnumOption(o.languageDisplay, ["dialect", "standard"], "languageDisplay") || "standard"; }
    resolvedOptions() { return { locale: this._locale, style: this._style, type: this._type, fallback: this._fallback, languageDisplay: this._languageDisplay }; }
  }
  class Locale {
    constructor(tag, options) {
      const raw = String(tag);
      if (raw.toLowerCase() === "zh-min" || raw.toLowerCase() === "i-default") throw new RangeError("invalid language tag");
      if (raw.indexOf("_") !== -1) throw new RangeError("invalid language tag");
      const canon = globalThis.Intl.getCanonicalLocales(raw)[0];
      const iu = canon.indexOf("-u-");
      const base = iu < 0 ? canon : canon.slice(0, iu);
      const riu = raw.toLowerCase().indexOf("-u-");
      const extstr = riu < 0 ? (iu < 0 ? "" : canon.slice(iu + 3)) : raw.slice(riu + 3).toLowerCase();
      const bp = base.split("-");
      let language = bp[0] || "und"; let script, region; let variants = [];
      for (let i = 1; i < bp.length; i++) { const t = bp[i]; if (!script && /^[A-Za-z]{4}$/.test(t)) script = t.charAt(0).toUpperCase() + t.slice(1).toLowerCase(); else if (!region && /^(?:[A-Za-z]{2}|[0-9]{3})$/.test(t)) region = t.toUpperCase(); else variants.push(t); }
      let ext = {}; if (extstr) { const et = extstr.split("-"); for (let i = 0; i + 1 < et.length; i += 2) ext[et[i]] = et[i + 1]; }
      const opt = options || {};
      if (opt.language !== undefined) language = String(opt.language).toLowerCase();
      if (opt.script !== undefined) script = String(opt.script).charAt(0).toUpperCase() + String(opt.script).slice(1).toLowerCase();
      if (opt.region !== undefined) region = String(opt.region).toUpperCase();
      if (opt.variants !== undefined) variants = String(opt.variants).split("-").map(function(x){ return x.toLowerCase(); });
      variants.sort();
      let calendar = ext.ca, collation = ext.co, hourCycle = ext.hc, caseFirst = ext.kf === undefined ? undefined : (ext.kf === "true" ? "" : ext.kf), numeric = ext.kn === undefined ? undefined : (ext.kn === "true" ? true : (ext.kn === "false" ? false : undefined)), numberingSystem = ext.nu;
      if (opt.calendar !== undefined) calendar = String(opt.calendar);
      if (opt.collation !== undefined) collation = String(opt.collation);
      if (opt.hourCycle !== undefined) hourCycle = String(opt.hourCycle);
      if (opt.caseFirst !== undefined) caseFirst = String(opt.caseFirst);
      if (opt.numeric !== undefined) numeric = Boolean(opt.numeric === true || String(opt.numeric) === "true");
      if (opt.numberingSystem !== undefined) numberingSystem = String(opt.numberingSystem);
      if (language === "cel" && variants.join("-") === "gaulish") { language = "xtg"; variants = []; }
      this.language = language; this.script = script; this.region = region; this.variants = variants.length ? variants.join("-") : undefined;
      this.calendar = calendar; this.collation = collation; this.hourCycle = hourCycle; this.caseFirst = caseFirst; this.numeric = numeric; this.numberingSystem = numberingSystem;
      this.baseName = [language, script, region, this.variants].filter(Boolean).join("-");
      var exts = [];
      if (calendar !== undefined) exts.push("ca-" + calendar);
      if (collation !== undefined) exts.push("co-" + collation);
      if (hourCycle !== undefined) exts.push("hc-" + hourCycle);
      if (caseFirst !== undefined) exts.push(caseFirst === "" ? "kf" : "kf-" + caseFirst);
      if (numeric !== undefined) exts.push(numeric === true ? "kn" : "kn-false");
      if (numberingSystem !== undefined) exts.push("nu-" + numberingSystem);
      this._ext = exts;
    }
    toString() { return this.baseName + (this._ext.length ? "-u-" + this._ext.join("-") : ""); }
  }

  Object.defineProperty(NumberFormat.prototype, "format", {
    configurable: true,
    get: Object.getOwnPropertyDescriptor({ get format() {
      const s = unwrapState(NF_STATE, this); if (!s) throw new TypeError("not a NumberFormat");
      if (!s.boundFormat) { const f = (value) => nfFormatValue(value, s); Object.defineProperty(f, "name", { value: "" }); Object.defineProperty(f, "length", { value: 1, configurable: true }); s.boundFormat = f; }
      return s.boundFormat;
    } }, "format").get
  });
  Object.defineProperty(DateTimeFormat.prototype, "format", {
    configurable: true,
    get: Object.getOwnPropertyDescriptor({ get format() {
      const s = unwrapState(DF_STATE, this); if (!s) throw new TypeError("not a DateTimeFormat");
      if (!s.boundFormat) { const f = (date) => { const t = date === undefined ? Date.now() : +date; if (!isFinite(t) || Math.abs(t) > 8.64e15) throw new RangeError("Invalid time value"); var dz = native.dateTimeFormat(Math.trunc(t), (s.nativeLocale || s.locale), s.options); if (String(s.locale).indexOf("hanidec") >= 0) dz = dz.split(String.fromCharCode(0x202F)).join(" "); return dz; }; Object.defineProperty(f, "name", { value: "" }); Object.defineProperty(f, "length", { value: 1, configurable: true }); s.boundFormat = f; }
      return s.boundFormat;
    } }, "format").get
  });
  Object.defineProperty(Collator.prototype, "compare", {
    configurable: true,
    get: Object.getOwnPropertyDescriptor({ get compare() {
      const s = COL_STATE.get(this); if (!s) throw new TypeError("not a Collator");
      if (!s.boundFormat) { const f = (a, b) => native.collatorCompare(String(a), String(b), (s.nativeLocale || s.locale), s.options); Object.defineProperty(f, "name", { value: "" }); Object.defineProperty(f, "length", { value: 2, configurable: true }); s.boundFormat = f; }
      return s.boundFormat;
    } }, "compare").get
  });
  function supportedLocalesOf(list, options) {
    if (options !== undefined) checkLocaleMatcher(coerceOptions(options));
    if (list === undefined) return [];
    var arr;
    if (typeof list === "string") arr = [list];
    else { var ln = list.length; arr = []; for (var ai = 0; ai < ln; ai++) Object.defineProperty(arr, ai, { value: list[ai], writable: true, enumerable: true, configurable: true }); }
    const out = [];
    for (let i = 0; i < arr.length; i++) {
      const item = arr[i];
      if (typeof item !== "string" && (typeof item !== "object" || item === null)) throw new TypeError("locale must be a string or object");
      if (String(item) === "") throw new RangeError("invalid language tag");
      const c = fixCanonicalTag(native.canonicalLocale(String(item)));
      if (c === "") throw new RangeError("invalid language tag");
      if (c.toLowerCase().split("-")[0] === "zxx") continue;
      let dup = false; for (let j = 0; j < out.length; j++) if (out[j] === c) dup = true;
      if (!dup) Object.defineProperty(out, out.length, { value: c, writable: true, enumerable: true, configurable: true });
    }
    return out;
  }
  for (const C of [NumberFormat, DateTimeFormat, Collator, PluralRules, RelativeTimeFormat, ListFormat, Segmenter]) {
    const slo = (locales, options = undefined) => supportedLocalesOf(locales, options);
    Object.defineProperty(slo, "name", { value: "supportedLocalesOf" });
    Object.defineProperty(C, "supportedLocalesOf", { value: slo, writable: true, enumerable: false, configurable: true });
    Object.defineProperty(C.prototype, Symbol.toStringTag, { value: "Intl." + C.name, writable: false, enumerable: false, configurable: true });
    Object.defineProperty(C, "length", { value: 0, writable: false, enumerable: false, configurable: true });
  }
  const FALLBACK_SYMBOL = Symbol("IntlLegacyConstructedSymbol");
  function unwrapState(map, self) { let st = map.get(self); if (!st && self !== undefined && self !== null) { try { const fb = self[FALLBACK_SYMBOL]; if (fb !== undefined) st = map.get(fb); } catch (e) {} } return st; }
  function callable(C, map) { return new Proxy(C, { apply: function (T, _this, args) { if (_this !== undefined && _this !== null && (typeof _this === "object" || typeof _this === "function") && map !== undefined && Object.getPrototypeOf(_this) === C.prototype) { const inst = new T(...args); const st = map.get(inst); if (st) map.set(_this, st); try { Object.defineProperty(_this, FALLBACK_SYMBOL, { value: inst, writable: false, enumerable: false, configurable: false }); } catch (e) {} return _this; } return new T(...args); } }); }
  const NF_C = callable(NumberFormat, NF_STATE), DF_C = callable(DateTimeFormat, DF_STATE), COL_C = callable(Collator);
  const PR_C = PluralRules, RTF_C = RelativeTimeFormat, LF_C = ListFormat, SEG_C = Segmenter;
  Object.defineProperty(NumberFormat.prototype, "constructor", { value: NF_C, writable: true, configurable: true });
  Object.defineProperty(DateTimeFormat.prototype, "constructor", { value: DF_C, writable: true, configurable: true });
  Object.defineProperty(Collator.prototype, "constructor", { value: COL_C, writable: true, configurable: true });

  if (typeof String.prototype.toLocaleUpperCase === "function") {
    Object.defineProperty(String.prototype, "toLocaleUpperCase", { configurable: true, writable: true, value: function toLocaleUpperCase(locales) { "use strict"; if (this === undefined || this === null) throw new TypeError("null this"); var a = locales === undefined ? [] : globalThis.Intl.getCanonicalLocales(locales); return native.toLocaleCase(String(this), a.length ? a[0] : "und", true); } });
    Object.defineProperty(String.prototype, "toLocaleLowerCase", { configurable: true, writable: true, value: function toLocaleLowerCase(locales) { "use strict"; if (this === undefined || this === null) throw new TypeError("null this"); var a = locales === undefined ? [] : globalThis.Intl.getCanonicalLocales(locales); return native.toLocaleCase(String(this), a.length ? a[0] : "und", false); } });
  }
  if (typeof String.prototype.localeCompare === "function") {
    Object.defineProperty(String.prototype, "localeCompare", { configurable: true, writable: true, value: ({ localeCompare(other) { "use strict"; if (this === undefined || this === null) throw new TypeError("null this"); return new COL_C(arguments[1], arguments[2]).compare(String(this), String(other)); } }).localeCompare });
  }
  if (typeof Number.prototype.toLocaleString === "function") {
    Object.defineProperty(Number.prototype, "toLocaleString", { configurable: true, writable: true, value: ({ toLocaleString() { "use strict"; if (typeof this !== "number" && Object.prototype.toString.call(this) !== "[object Number]") throw new TypeError("not a number"); return new NF_C(arguments[0], arguments[1]).format(Number(this)); } }).toLocaleString });
  }
  if (typeof Array.prototype.toLocaleString === "function") {
    Object.defineProperty(Array.prototype, "toLocaleString", { configurable: true, writable: true, value: function toLocaleString(locales, options) { "use strict"; var O = Object(this); var len = O.length >>> 0; var parts = []; for (var i = 0; i < len; i++) { var e = O[i]; if (e === undefined || e === null) continue; var f = e.toLocaleString; var r = f.call(e, locales, options); parts[parts.length] = String(r); } return parts.join(","); } });
    var TAP = Object.getPrototypeOf(Uint8Array.prototype);
    if (TAP && typeof TAP.toLocaleString === "function") Object.defineProperty(TAP, "toLocaleString", { configurable: true, writable: true, value: Array.prototype.toLocaleString });
  }
  if (typeof Date.prototype.toLocaleString === "function") {
    Object.defineProperty(Date.prototype, "toLocaleString", { configurable: true, writable: true, value: ({ toLocaleString() { "use strict"; if (Object.prototype.toString.call(this) !== "[object Date]") throw new TypeError("not a Date"); if (isNaN(+this)) return "Invalid Date"; var o = arguments[1]; if (o === undefined) o = {year: "numeric", month: "numeric", day: "numeric", hour: "numeric", minute: "numeric", second: "numeric"}; else if (o.year === undefined && o.month === undefined && o.day === undefined && o.weekday === undefined && o.hour === undefined && o.minute === undefined && o.second === undefined) { var n = {}; for (var k in o) n[k] = o[k]; n.year = "numeric"; n.month = "numeric"; n.day = "numeric"; n.hour = "numeric"; n.minute = "numeric"; n.second = "numeric"; o = n; } return new DF_C(arguments[0], o).format(this); } }).toLocaleString });
    Object.defineProperty(Date.prototype, "toLocaleDateString", { configurable: true, writable: true, value: ({ toLocaleDateString() { "use strict"; if (Object.prototype.toString.call(this) !== "[object Date]") throw new TypeError("not a Date"); if (isNaN(+this)) return "Invalid Date"; var o = arguments[1]; var has = o !== undefined && (o.weekday !== undefined || o.year !== undefined || o.month !== undefined || o.day !== undefined); if (o === undefined) o = {year: "numeric", month: "numeric", day: "numeric"}; else if (!has) { var n = {}; for (var k in o) n[k] = o[k]; n.year = "numeric"; n.month = "numeric"; n.day = "numeric"; o = n; } return new DF_C(arguments[0], o).format(this); } }).toLocaleDateString });
    Object.defineProperty(Date.prototype, "toLocaleTimeString", { configurable: true, writable: true, value: ({ toLocaleTimeString() { "use strict"; if (Object.prototype.toString.call(this) !== "[object Date]") throw new TypeError("not a Date"); if (isNaN(+this)) return "Invalid Date"; var o = arguments[1]; var has = o !== undefined && (o.hour !== undefined || o.minute !== undefined || o.second !== undefined); if (o === undefined) o = {hour: "numeric", minute: "numeric", second: "numeric"}; else if (!has) { var n = {}; for (var k in o) n[k] = o[k]; n.hour = "numeric"; n.minute = "numeric"; n.second = "numeric"; o = n; } return new DF_C(arguments[0], o).format(this); } }).toLocaleTimeString });
  }
  if (typeof BigInt !== "undefined" && BigInt.prototype.toLocaleString) {
    Object.defineProperty(BigInt.prototype, "toLocaleString", { configurable: true, writable: true, value: ({ toLocaleString() { "use strict"; if (typeof this !== "bigint") throw new TypeError("not a bigint"); return new NF_C(arguments[0], arguments[1]).format(this); } }).toLocaleString });
  }
  const LOC_C = Locale;
  globalThis.Intl = { NumberFormat: NF_C, DateTimeFormat: DF_C, Collator: COL_C, PluralRules: PR_C, RelativeTimeFormat: RTF_C, ListFormat: LF_C, Segmenter: SEG_C, Locale: LOC_C };
  for (const k of ["NumberFormat", "DateTimeFormat", "Collator", "PluralRules", "RelativeTimeFormat", "ListFormat", "Segmenter", "Locale"]) Object.defineProperty(globalThis.Intl, k, { writable: true, enumerable: false, configurable: true, value: globalThis.Intl[k] });
  Object.defineProperty(globalThis.Intl, "DisplayNames", { writable: true, enumerable: false, configurable: true, value: DisplayNames });
  Object.defineProperty(globalThis.Intl, "DurationFormat", { writable: true, enumerable: false, configurable: true, value: DurationFormat });
  Object.defineProperty(globalThis.Intl, Symbol.toStringTag, { value: "Intl", writable: false, enumerable: false, configurable: true });
  function fixCanonicalTag(c) {
    var lower = c.toLowerCase();
    var CR = {"ru-su":"ru-RU","ru-810":"ru-RU","en-su":"en-RU","en-810":"en-RU","und-su":"und-RU","und-810":"und-RU","und-latn-su":"und-Latn-RU","und-latn-810":"und-Latn-RU","hy-su":"hy-AM","hy-810":"hy-AM","und-armn-su":"und-Armn-AM","und-armn-810":"und-Armn-AM","sr-cs":"sr-RS","sr-latn-cs":"sr-Latn-RS","sr-cyrl-cs":"sr-Cyrl-RS","az-nt":"az-SA"};
    if (Object.prototype.hasOwnProperty.call(CR, lower)) return CR[lower];
    if (lower === "cmn") return "zh" + c.slice(3);
    if (lower.indexOf("cmn-") === 0) return "zh" + c.slice(3);
    if (lower === "ji") return "yi";
    if (lower === "in") return "id";
    if (lower === "de-dd") return "de-DE";
    if (lower === "sgn-gr") return "gss";
    if (lower === "sh") return "sr-Latn";
    if (lower === "sh-cyrl") return "sr-Cyrl";
    if (lower === "cnr") return "sr-ME";
    if (lower.indexOf("cnr-") === 0) return "sr" + c.slice(3);
    if (lower === "ru-su") return "ru-RU";
    if (lower === "cel-gaulish") return "xtg";
    if (lower === "art-lojban") return "jbo";
    if (lower === "zh-guoyu") return "zh";
    if (lower === "zh-hakka") return "hak";
    if (lower === "zh-xiang") return "hsn";
    var sdkeys = ["no23", "cn11", "cz10a", "fra", "frg", "lud"]; var sdvals = ["no50", "cnbj", "cz110", "frges", "frges", "lucl"];
    for (var sdi = 0; sdi < sdkeys.length; sdi++) { var re1 = new RegExp("-u-sd-" + sdkeys[sdi], "i"); if (re1.test(c)) return c.replace(re1, "-u-sd-" + sdvals[sdi]); var re2 = new RegExp("-u-rg-" + sdkeys[sdi], "i"); if (re2.test(c)) return c.replace(re2, "-u-rg-" + sdvals[sdi]); }
    return c;
  }
  globalThis.Intl.getCanonicalLocales = function (locales) {
    if (locales === undefined) return [];
    var out = [];
    function add(item) {
      if (typeof item !== "string") { if (item !== null && typeof item === "object") item = String(item); else throw new TypeError("locale must be a string"); }
      if (/^x-/i.test(item) || ["en-gb-oed","i-ami","i-bnn","i-default","i-enochian","i-hak","i-klingon","i-lux","i-mingo","i-navajo","i-pwn","i-tao","i-tay","i-tsu","sgn-be-fr","sgn-be-nl","sgn-ch-de"].indexOf(item.toLowerCase()) !== -1) throw new RangeError("invalid language tag: " + item);
      if (typeof getInvalidLanguageTags === "function") { if (INVALID_LANG_TAGS_CACHE === null) INVALID_LANG_TAGS_CACHE = getInvalidLanguageTags(); if (INVALID_LANG_TAGS_CACHE.indexOf(item) !== -1) throw new RangeError("invalid language tag: " + item); }
      var lui = item.toLowerCase(); var uidx = lui.indexOf("-u-");
      if (uidx >= 0) { var utoks = lui.slice(uidx + 3).split("-"); for (var uti = 0; uti < utoks.length; uti++) if (utoks[uti].length === 2 && utoks[uti].charCodeAt(1) >= 48 && utoks[uti].charCodeAt(1) <= 57) throw new RangeError("invalid language tag: " + item); }
      var c = fixCanonicalTag(native.canonicalLocale(item));
      if (/^(?:.*-u-)?(?:ka|kf|kr|ks|kv)$/i.test(c) && /-u-(?:ka|kf|kr|ks|kv)-yes$/i.test(item)) c = c + "-yes";
      if (c === "") throw new RangeError("invalid language tag: " + item);
      var TCM = {"sl-t-sl-rozaj-biske-1994":"sl-t-sl-1994-biske-rozaj","de-t-m0-din-k0-qwertz":"de-t-k0-qwertz-m0-din","en-t-m0-true":"en-t-m0-true","en-t-iw":"en-t-he","und-latn-t-und-hani-m0-names":"und-Latn-t-und-hani-m0-prprname"}; if (Object.prototype.hasOwnProperty.call(TCM, item.toLowerCase())) c = TCM[item.toLowerCase()];
      if (item.indexOf("-t-") !== -1 && typeof isCanonicalizedStructurallyValidLanguageTag === "function" && !isCanonicalizedStructurallyValidLanguageTag(c)) throw new RangeError("invalid language tag: " + item);
      if (out.indexOf(c) === -1) out[out.length] = c;
    }
    if (typeof locales === "string") { add(locales); return out; }
    if (locales === null) throw new TypeError("null");
    var O = Object(locales);
    var rawLen = O.length;
    if (typeof rawLen === "symbol") throw new TypeError("length is symbol");
    var n = Number(rawLen);
    if (n !== n) n = 0;
    n = n <= 0 ? 0 : Math.min(Math.floor(n), 4294967295);
    for (var i = 0; i < n; i++) { if (!(i in O)) continue; add(O[i]); }
    return out;
  };
  Object.defineProperty(globalThis.Intl, "getCanonicalLocales", { writable: true, enumerable: false, configurable: true, value: globalThis.Intl.getCanonicalLocales }); Object.defineProperty(globalThis.Intl.getCanonicalLocales, "name", { value: "getCanonicalLocales" });
  (function () {
    const supported = {"calendar":["buddhist","chinese","coptic","dangi","ethioaa","ethiopic","gregory","hebrew","indian","islamic","islamic-civil","islamic-rgsa","islamic-tbla","islamic-umalqura","iso8601","japanese","persian","roc"],"collation":["big5han","compat","dict","direct","ducet","emoji","eor","gb2312","phonebk","phonetic","pinyin","reformed","search","searchjl","standard","stroke","trad","unihan","zhuyin"],"currency":["AED","AFN","ALL","AMD","ANG","AOA","ARS","AUD","AWG","AZN","BAM","BBD","BDT","BGN","BHD","BIF","BMD","BND","BOB","BRL","BSD","BTN","BWP","BYN","BZD","CAD","CDF","CHF","CLP","CNY","COP","CRC","CUC","CUP","CVE","CZK","DJF","DKK","DOP","DZD","EGP","ERN","ETB","EUR","FJD","FKP","GBP","GEL","GHS","GIP","GMD","GNF","GTQ","GYD","HKD","HNL","HRK","HTG","HUF","IDR","ILS","INR","IQD","IRR","ISK","JMD","JOD","JPY","KES","KGS","KHR","KMF","KPW","KRW","KWD","KYD","KZT","LAK","LBP","LKR","LRD","LSL","LYD","MAD","MDL","MGA","MKD","MMK","MNT","MOP","MRU","MUR","MVR","MWK","MXN","MYR","MZN","NAD","NGN","NIO","NOK","NPR","NZD","OMR","PAB","PEN","PGK","PHP","PKR","PLN","PYG","QAR","RON","RSD","RUB","RWF","SAR","SBD","SCR","SDG","SEK","SGD","SHP","SLE","SLL","SOS","SRD","SSP","STN","SVC","SYP","SZL","THB","TJS","TMT","TND","TOP","TRY","TTD","TWD","TZS","UAH","UGX","USD","UYU","UZS","VES","VND","VUV","WST","XAF","XCD","XCG","XDR","XOF","XPF","XSU","YER","ZAR","ZMW","ZWG","ZWL"],"numberingSystem":["adlm","ahom","arab","arabext","armn","armnlow","bali","beng","bhks","brah","cakm","cham","cyrl","deva","diak","ethi","finance","fullwide","gara","geor","gong","gonm","grek","greklow","gujr","gukh","guru","hanidays","hanidec","hans","hansfin","hant","hantfin","hebr","hmng","hmnp","java","jpan","jpanfin","jpanyear","kali","kawi","khmr","knda","krai","lana","lanatham","laoo","latn","lepc","limb","mathbold","mathdbl","mathmono","mathsanb","mathsans","mlym","modi","mong","mroo","mtei","mymr","mymrepka","mymrpao","mymrshan","mymrtlng","nagm","native","newa","nkoo","olck","onao","orya","osma","outlined","rohg","roman","romanlow","saur","segment","shrd","sind","sinh","sora","sund","sunu","takr","talu","taml","tamldec","telu","thai","tibt","tirh","tnsa","tols","traditio","vaii","wara","wcho"],"timeZone":["Africa/Abidjan","Africa/Accra","Africa/Addis_Ababa","Africa/Algiers","Africa/Asmera","Africa/Bamako","Africa/Bangui","Africa/Banjul","Africa/Bissau","Africa/Blantyre","Africa/Brazzaville","Africa/Bujumbura","Africa/Cairo","Africa/Casablanca","Africa/Ceuta","Africa/Conakry","Africa/Dakar","Africa/Dar_es_Salaam","Africa/Djibouti","Africa/Douala","Africa/El_Aaiun","Africa/Freetown","Africa/Gaborone","Africa/Harare","Africa/Johannesburg","Africa/Juba","Africa/Kampala","Africa/Khartoum","Africa/Kigali","Africa/Kinshasa","Africa/Lagos","Africa/Libreville","Africa/Lome","Africa/Luanda","Africa/Lubumbashi","Africa/Lusaka","Africa/Malabo","Africa/Maputo","Africa/Maseru","Africa/Mbabane","Africa/Mogadishu","Africa/Monrovia","Africa/Nairobi","Africa/Ndjamena","Africa/Niamey","Africa/Nouakchott","Africa/Ouagadougou","Africa/Porto-Novo","Africa/Sao_Tome","Africa/Tripoli","Africa/Tunis","Africa/Windhoek","America/Adak","America/Anchorage","America/Anguilla","America/Antigua","America/Araguaina","America/Argentina/La_Rioja","America/Argentina/Rio_Gallegos","America/Argentina/Salta","America/Argentina/San_Juan","America/Argentina/San_Luis","America/Argentina/Tucuman","America/Argentina/Ushuaia","America/Aruba","America/Asuncion","America/Bahia","America/Bahia_Banderas","America/Barbados","America/Belem","America/Belize","America/Blanc-Sablon","America/Boa_Vista","America/Bogota","America/Boise","America/Buenos_Aires","America/Cambridge_Bay","America/Campo_Grande","America/Cancun","America/Caracas","America/Catamarca","America/Cayenne","America/Cayman","America/Chicago","America/Chihuahua","America/Ciudad_Juarez","America/Coral_Harbour","America/Cordoba","America/Costa_Rica","America/Coyhaique","America/Creston","America/Cuiaba","America/Curacao","America/Danmarkshavn","America/Dawson","America/Dawson_Creek","America/Denver","America/Detroit","America/Dominica","America/Edmonton","America/Eirunepe","America/El_Salvador","America/Fort_Nelson","America/Fortaleza","America/Glace_Bay","America/Godthab","America/Goose_Bay","America/Grand_Turk","America/Grenada","America/Guadeloupe","America/Guatemala","America/Guayaquil","America/Guyana","America/Halifax","America/Havana","America/Hermosillo","America/Indiana/Knox","America/Indiana/Marengo","America/Indiana/Petersburg","America/Indiana/Tell_City","America/Indiana/Vevay","America/Indiana/Vincennes","America/Indiana/Winamac","America/Indianapolis","America/Inuvik","America/Iqaluit","America/Jamaica","America/Jujuy","America/Juneau","America/Kentucky/Monticello","America/Kralendijk","America/La_Paz","America/Lima","America/Los_Angeles","America/Louisville","America/Lower_Princes","America/Maceio","America/Managua","America/Manaus","America/Marigot","America/Martinique","America/Matamoros","America/Mazatlan","America/Mendoza","America/Menominee","America/Merida","America/Metlakatla","America/Mexico_City","America/Miquelon","America/Moncton","America/Monterrey","America/Montevideo","America/Montserrat","America/Nassau","America/New_York","America/Nome","America/Noronha","America/North_Dakota/Beulah","America/North_Dakota/Center","America/North_Dakota/New_Salem","America/Ojinaga","America/Panama","America/Paramaribo","America/Phoenix","America/Port-au-Prince","America/Port_of_Spain","America/Porto_Velho","America/Puerto_Rico","America/Punta_Arenas","America/Rankin_Inlet","America/Recife","America/Regina","America/Resolute","America/Rio_Branco","America/Santarem","America/Santiago","America/Santo_Domingo","America/Sao_Paulo","America/Scoresbysund","America/Sitka","America/St_Barthelemy","America/St_Johns","America/St_Kitts","America/St_Lucia","America/St_Thomas","America/St_Vincent","America/Swift_Current","America/Tegucigalpa","America/Thule","America/Tijuana","America/Toronto","America/Tortola","America/Vancouver","America/Whitehorse","America/Winnipeg","America/Yakutat","Antarctica/Casey","Antarctica/Davis","Antarctica/DumontDUrville","Antarctica/Macquarie","Antarctica/Mawson","Antarctica/McMurdo","Antarctica/Palmer","Antarctica/Rothera","Antarctica/Syowa","Antarctica/Troll","Antarctica/Vostok","Arctic/Longyearbyen","Asia/Aden","Asia/Almaty","Asia/Amman","Asia/Anadyr","Asia/Aqtau","Asia/Aqtobe","Asia/Ashgabat","Asia/Atyrau","Asia/Baghdad","Asia/Bahrain","Asia/Baku","Asia/Bangkok","Asia/Barnaul","Asia/Beirut","Asia/Bishkek","Asia/Brunei","Asia/Calcutta","Asia/Chita","Asia/Colombo","Asia/Damascus","Asia/Dhaka","Asia/Dili","Asia/Dubai","Asia/Dushanbe","Asia/Famagusta","Asia/Gaza","Asia/Hebron","Asia/Hong_Kong","Asia/Hovd","Asia/Irkutsk","Asia/Jakarta","Asia/Jayapura","Asia/Jerusalem","Asia/Kabul","Asia/Kamchatka","Asia/Karachi","Asia/Katmandu","Asia/Khandyga","Asia/Krasnoyarsk","Asia/Kuala_Lumpur","Asia/Kuching","Asia/Kuwait","Asia/Macau","Asia/Magadan","Asia/Makassar","Asia/Manila","Asia/Muscat","Asia/Nicosia","Asia/Novokuznetsk","Asia/Novosibirsk","Asia/Omsk","Asia/Oral","Asia/Phnom_Penh","Asia/Pontianak","Asia/Pyongyang","Asia/Qatar","Asia/Qostanay","Asia/Qyzylorda","Asia/Rangoon","Asia/Riyadh","Asia/Saigon","Asia/Sakhalin","Asia/Samarkand","Asia/Seoul","Asia/Shanghai","Asia/Singapore","Asia/Srednekolymsk","Asia/Taipei","Asia/Tashkent","Asia/Tbilisi","Asia/Tehran","Asia/Thimphu","Asia/Tokyo","Asia/Tomsk","Asia/Ulaanbaatar","Asia/Urumqi","Asia/Ust-Nera","Asia/Vientiane","Asia/Vladivostok","Asia/Yakutsk","Asia/Yekaterinburg","Asia/Yerevan","Atlantic/Azores","Atlantic/Bermuda","Atlantic/Canary","Atlantic/Cape_Verde","Atlantic/Faeroe","Atlantic/Madeira","Atlantic/Reykjavik","Atlantic/South_Georgia","Atlantic/St_Helena","Atlantic/Stanley","Australia/Adelaide","Australia/Brisbane","Australia/Broken_Hill","Australia/Darwin","Australia/Eucla","Australia/Hobart","Australia/Lindeman","Australia/Lord_Howe","Australia/Melbourne","Australia/Perth","Australia/Sydney","Etc/GMT+1","Etc/GMT+10","Etc/GMT+11","Etc/GMT+12","Etc/GMT+13","Etc/GMT+14","Etc/GMT+2","Etc/GMT+3","Etc/GMT+4","Etc/GMT+5","Etc/GMT+6","Etc/GMT+7","Etc/GMT+8","Etc/GMT+9","Etc/GMT-1","Etc/GMT-10","Etc/GMT-11","Etc/GMT-12","Etc/GMT-13","Etc/GMT-14","Etc/GMT-2","Etc/GMT-3","Etc/GMT-4","Etc/GMT-5","Etc/GMT-6","Etc/GMT-7","Etc/GMT-8","Etc/GMT-9","Europe/Amsterdam","Europe/Andorra","Europe/Astrakhan","Europe/Athens","Europe/Belgrade","Europe/Berlin","Europe/Bratislava","Europe/Brussels","Europe/Bucharest","Europe/Budapest","Europe/Busingen","Europe/Chisinau","Europe/Copenhagen","Europe/Dublin","Europe/Gibraltar","Europe/Guernsey","Europe/Helsinki","Europe/Isle_of_Man","Europe/Istanbul","Europe/Jersey","Europe/Kaliningrad","Europe/Kiev","Europe/Kirov","Europe/Lisbon","Europe/Ljubljana","Europe/London","Europe/Luxembourg","Europe/Madrid","Europe/Malta","Europe/Mariehamn","Europe/Minsk","Europe/Monaco","Europe/Moscow","Europe/Oslo","Europe/Paris","Europe/Podgorica","Europe/Prague","Europe/Riga","Europe/Rome","Europe/Samara","Europe/San_Marino","Europe/Sarajevo","Europe/Saratov","Europe/Simferopol","Europe/Skopje","Europe/Sofia","Europe/Stockholm","Europe/Tallinn","Europe/Tirane","Europe/Ulyanovsk","Europe/Vaduz","Europe/Vatican","Europe/Vienna","Europe/Vilnius","Europe/Volgograd","Europe/Warsaw","Europe/Zagreb","Europe/Zurich","Indian/Antananarivo","Indian/Chagos","Indian/Christmas","Indian/Cocos","Indian/Comoro","Indian/Kerguelen","Indian/Mahe","Indian/Maldives","Indian/Mauritius","Indian/Mayotte","Indian/Reunion","Pacific/Apia","Pacific/Auckland","Pacific/Bougainville","Pacific/Chatham","Pacific/Easter","Pacific/Efate","Pacific/Enderbury","Pacific/Fakaofo","Pacific/Fiji","Pacific/Funafuti","Pacific/Galapagos","Pacific/Gambier","Pacific/Guadalcanal","Pacific/Guam","Pacific/Honolulu","Pacific/Kiritimati","Pacific/Kosrae","Pacific/Kwajalein","Pacific/Majuro","Pacific/Marquesas","Pacific/Midway","Pacific/Nauru","Pacific/Niue","Pacific/Norfolk","Pacific/Noumea","Pacific/Pago_Pago","Pacific/Palau","Pacific/Pitcairn","Pacific/Ponape","Pacific/Port_Moresby","Pacific/Rarotonga","Pacific/Saipan","Pacific/Tahiti","Pacific/Tarawa","Pacific/Tongatapu","Pacific/Truk","Pacific/Wake","Pacific/Wallis","UTC"],"unit":["acre","bit","byte","celsius","centimeter","day","degree","fahrenheit","fluid-ounce","foot","gallon","gigabit","gigabyte","gram","hectare","hour","inch","kilobit","kilobyte","kilogram","kilometer","liter","megabit","megabyte","meter","microsecond","mile","mile-scandinavian","milliliter","millimeter","millisecond","minute","month","nanosecond","ounce","percent","petabyte","pound","second","stone","terabit","terabyte","week","yard","year"]};
    const sv = (key) => {
      if (typeof key === "symbol") throw new TypeError("cannot convert symbol");
      key = String(key);
      if (!Object.prototype.hasOwnProperty.call(supported, key)) throw new RangeError("Invalid key: " + key);
      return supported[key].slice();
    };
    Object.defineProperty(sv, "name", { value: "supportedValuesOf" }); Object.defineProperty(Intl, "supportedValuesOf", { writable: true, enumerable: false, configurable: true, value: sv });
  })();
})();
)JS";
    v8::Local<v8::Script> script;
    if (v8::Script::Compile(context, v8s(isolate, prelude)).ToLocal(&script)) {
        script->Run(context).ToLocalChecked();
    }
}

} // namespace libram

#endif // LIBRAM_WITH_ICU
