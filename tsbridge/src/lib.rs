use std::ffi::{c_char, CStr, CString};
use std::panic::{catch_unwind, AssertUnwindSafe};
use std::path::Path;

use oxc_allocator::Allocator;
use oxc_ast::ast::{
    CallExpression, Class, ClassElement, Declaration, ExportDefaultDeclarationKind, Expression,
    ModuleDeclaration, PropertyDefinition, PropertyKey,
};
use oxc_codegen::{Codegen, CodegenOptions};
use oxc_parser::Parser;
use oxc_semantic::SemanticBuilder;
use oxc_sourcemap::SourceMap;
use oxc_span::{GetSpan, SourceType};
use oxc_transformer::{TransformOptions, Transformer};

#[repr(C)]
pub struct V8JsTsResult {
    pub code: *mut c_char,
    pub source_map: *mut c_char,
    pub error: *mut c_char,
}

impl V8JsTsResult {
    fn error(message: String) -> Self {
        Self {
            code: std::ptr::null_mut(),
            source_map: std::ptr::null_mut(),
            error: CString::new(message)
                .unwrap_or_else(|_| CString::new("unknown error").unwrap())
                .into_raw(),
        }
    }

    fn success(code: String, source_map: String) -> Self {
        Self {
            code: CString::new(code)
                .unwrap_or_else(|_| CString::new("").unwrap())
                .into_raw(),
            source_map: CString::new(source_map)
                .unwrap_or_else(|_| CString::new("").unwrap())
                .into_raw(),
            error: CString::new("").unwrap().into_raw(),
        }
    }
}

fn decorator_name(expression: &Expression) -> Option<String> {
    match expression {
        Expression::Identifier(identifier) => Some(identifier.name.as_str().to_string()),
        Expression::StaticMemberExpression(member) => {
            let object = match &member.object {
                Expression::Identifier(identifier) => identifier.name.as_str(),
                _ => return None,
            };
            Some(format!("{}.{}", object, member.property.name.as_str()))
        }
        Expression::CallExpression(call) => decorator_name(&call.callee),
        _ => None,
    }
}

fn decorator_call<'a>(expression: &'a Expression<'a>) -> Option<&'a CallExpression<'a>> {
    match expression {
        Expression::CallExpression(call) => Some(call),
        _ => None,
    }
}

fn is_tool_decorator(name: &str) -> bool {
    name == "tool" || name == "godot.tool" || name == "Godot.tool"
}

fn is_export_decorator(name: &str) -> bool {
    matches!(
        name,
        "bind"
            | "Bind"
            | "godot.bind"
            | "Godot.bind"
            | "Export"
            | "exportProperty"
            | "godot.export"
            | "Godot.export"
    )
}

fn property_name(key: &PropertyKey) -> Option<String> {
    match key {
        PropertyKey::StaticIdentifier(identifier) => Some(identifier.name.as_str().to_string()),
        _ => None,
    }
}

fn argument_source<'a>(
    call: Option<&CallExpression<'a>>,
    source: &'a str,
) -> Result<String, String> {
    let Some(call) = call else {
        return Ok(String::new());
    };
    let Some(argument) = call.arguments.first() else {
        return Ok(String::new());
    };
    let Some(expression) = argument.as_expression() else {
        return Err("spread arguments are not supported in Godot decorators".to_string());
    };
    let span = expression.span();
    source
        .get(span.start as usize..span.end as usize)
        .map(ToString::to_string)
        .ok_or_else(|| "invalid decorator argument span".to_string())
}

fn ts_type_name(annotation: &str) -> Option<&'static str> {
    let text = annotation.trim().trim_start_matches(':').trim();
    let base = text.split('|').next().unwrap_or(text).trim();
    match base {
        "number" => Some("float"),
        "string" => Some("String"),
        "boolean" => Some("bool"),
        "Vector2" => Some("Vector2"),
        "Vector2i" => Some("Vector2i"),
        "Vector3" => Some("Vector3"),
        "Vector3i" => Some("Vector3i"),
        "Vector4" => Some("Vector4"),
        "Color" => Some("Color"),
        "Rect2" => Some("Rect2"),
        "Array" => Some("Array"),
        "Dictionary" => Some("Dictionary"),
        _ if base.ends_with("[]") => Some("Array"),
        _ => None,
    }
}

fn inferred_export_metadata(definition: &PropertyDefinition<'_>, source: &str) -> String {
    let mut fields: Vec<String> = Vec::new();
    if let Some(annotation) = &definition.type_annotation {
        let span = annotation.span();
        if let Some(type_text) = source.get(span.start as usize..span.end as usize) {
            if let Some(godot_type) = ts_type_name(type_text) {
                fields.push(format!("\"type\": \"{}\"", godot_type));
            }
        }
    }
    if let Some(value) = &definition.value {
        let span = value.span();
        if let Some(value_text) = source.get(span.start as usize..span.end as usize) {
            fields.push(format!("\"default\": {}", value_text.trim()));
        }
    }
    if fields.is_empty() {
        "{}".to_string()
    } else {
        format!("{{ {} }}", fields.join(", "))
    }
}

fn is_signal_field_initializer(definition: &PropertyDefinition<'_>, source: &str) -> bool {
    let Some(value) = &definition.value else {
        return false;
    };
    let span = value.span();
    let Some(text) = source.get(span.start as usize..span.end as usize) else {
        return false;
    };
    let text = text.trim();
    text.starts_with("godot.signal") || text.starts_with("signal<") || text.starts_with("signal(")
}

fn process_class(
    class: &mut Class<'_>,
    source: &str,
    assignments: &mut Vec<String>,
) -> Result<(), String> {
    let Some(identifier) = class.id.as_ref() else {
        if !class.decorators.is_empty()
            || class.body.body.iter().any(|element| match element {
                ClassElement::PropertyDefinition(definition) => !definition.decorators.is_empty(),
                ClassElement::AccessorProperty(accessor) => !accessor.decorators.is_empty(),
                ClassElement::MethodDefinition(method) => !method.decorators.is_empty(),
                _ => false,
            })
        {
            return Err("decorated classes must have a class name".to_string());
        }
        return Ok(());
    };
    let class_name = identifier.name.as_str().to_string();
    let mut is_tool = false;

    for decorator in class.decorators.iter() {
        let Some(name) = decorator_name(&decorator.expression) else {
            return Err(format!("unsupported decorator on class {}", class_name));
        };
        if is_tool_decorator(&name) {
            is_tool = true;
        } else {
            return Err(format!(
                "unsupported decorator @{} on class {}",
                name, class_name
            ));
        }
    }
    class.decorators.clear();

    let mut property_assignments = Vec::new();
    let mut signal_assignments = Vec::new();
    for element in class.body.body.iter_mut() {
        match element {
            ClassElement::PropertyDefinition(definition) => {
                let Some(field_name) = property_name(&definition.key) else {
                    if !definition.decorators.is_empty() {
                        return Err(format!(
                            "decorated property in {} must have a static name",
                            class_name
                        ));
                    }
                    continue;
                };
                if is_signal_field_initializer(definition, source) {
                    signal_assignments.push(field_name.clone());
                }
                for decorator in definition.decorators.iter() {
                    let Some(name) = decorator_name(&decorator.expression) else {
                        return Err(format!(
                            "unsupported decorator on {}.{}",
                            class_name, field_name
                        ));
                    };
                    if !is_export_decorator(&name) {
                        return Err(format!(
                            "unsupported decorator @{} on {}.{}",
                            name, class_name, field_name
                        ));
                    }
                    let value = argument_source(decorator_call(&decorator.expression), source)?;
                    let value = if value.trim().is_empty() || value.trim() == "{}" {
                        inferred_export_metadata(definition, source)
                    } else {
                        value
                    };
                    property_assignments.push((field_name.clone(), value));
                }
                definition.decorators.clear();
            }
            ClassElement::AccessorProperty(accessor) => {
                if !accessor.decorators.is_empty() {
                    return Err(format!(
                        "decorated accessor properties are not supported yet in {}; use a normal field",
                        class_name
                    ));
                }
            }
            ClassElement::MethodDefinition(method) => {
                if !method.decorators.is_empty() {
                    return Err(format!(
                        "method decorators are not supported yet ({})",
                        class_name
                    ));
                }
            }
            _ => {}
        }
    }

    if is_tool {
        assignments.push(format!("{}.tool = true;", class_name));
    }
    for signal_name in signal_assignments {
        assignments.push(format!(
            "{}.signals = Object.assign({}.signals || {{}}, {{ \"{}\": {{}} }});",
            class_name, class_name, signal_name
        ));
    }
    for (field_name, value) in property_assignments {
        assignments.push(format!(
            "{}.properties = Object.assign({}.properties || {{}}, {{ \"{}\": {} }});",
            class_name, class_name, field_name, value
        ));
    }
    Ok(())
}

fn process_program(
    program: &mut oxc_ast::ast::Program<'_>,
    source: &str,
) -> Result<Vec<String>, String> {
    let mut assignments = Vec::new();
    for statement in program.body.iter_mut() {
        if let Some(declaration) = statement.as_declaration_mut() {
            if let Declaration::ClassDeclaration(class) = declaration {
                process_class(class, source, &mut assignments)?;
            }
        }
        if let Some(module) = statement.as_module_declaration_mut() {
            if let ModuleDeclaration::ExportDefaultDeclaration(export) = module {
                match &mut export.declaration {
                    ExportDefaultDeclarationKind::ClassDeclaration(class) => {
                        process_class(class, source, &mut assignments)?;
                    }
                    ExportDefaultDeclarationKind::ClassExpression(expression) => {
                        process_class(expression, source, &mut assignments)?;
                    }
                    _ => {}
                }
            }
        }
    }
    Ok(assignments)
}

fn compile_impl(filename: &str, source: &str) -> Result<(String, String), String> {
    let allocator = Allocator::default();
    let source_type =
        SourceType::from_path(Path::new(filename)).map_err(|error| format!("{error:?}"))?;
    let parsed = Parser::new(&allocator, source, source_type).parse();
    if !parsed.diagnostics.is_empty() {
        let messages: Vec<String> = parsed
            .diagnostics
            .iter()
            .map(|diagnostic| format!("{diagnostic:?}"))
            .collect();
        return Err(messages.join("\n"));
    }

    let mut program = parsed.program;
    let assignments = process_program(&mut program, source)?;

    let semantic = SemanticBuilder::new()
        .with_check_syntax_error(true)
        .build(&program);
    if !semantic.diagnostics.is_empty() {
        let messages: Vec<String> = semantic
            .diagnostics
            .iter()
            .map(|diagnostic| format!("{diagnostic:?}"))
            .collect();
        return Err(messages.join("\n"));
    }
    let scoping = semantic.semantic.into_scoping();

    let transform_options = TransformOptions::default();
    let transformed = Transformer::new(&allocator, Path::new(filename), &transform_options)
        .build_with_scoping(scoping, &mut program);
    if !transformed.diagnostics.is_empty() {
        let messages: Vec<String> = transformed
            .diagnostics
            .iter()
            .map(|diagnostic| format!("{diagnostic:?}"))
            .collect();
        return Err(messages.join("\n"));
    }

    let generated = Codegen::new()
        .with_options(CodegenOptions {
            source_map_path: Some(Path::new(filename).to_path_buf()),
            ..CodegenOptions::default()
        })
        .build(&program);
    let mut code = generated.code;
    if !assignments.is_empty() {
        code.push('\n');
        for assignment in assignments {
            code.push_str(&assignment);
            code.push('\n');
        }
    }
    let source_map = generated
        .map
        .map(|map| map.to_json_string())
        .unwrap_or_default();
    Ok((code, source_map))
}

#[no_mangle]
pub extern "C" fn libram_ts_compile(
    filename: *const c_char,
    source: *const c_char,
) -> *mut V8JsTsResult {
    let result = catch_unwind(AssertUnwindSafe(|| {
        if filename.is_null() || source.is_null() {
            return V8JsTsResult::error("filename and source are required".to_string());
        }
        let filename = unsafe { CStr::from_ptr(filename) }
            .to_string_lossy()
            .to_string();
        let source = unsafe { CStr::from_ptr(source) }
            .to_string_lossy()
            .to_string();
        match compile_impl(&filename, &source) {
            Ok((code, source_map)) => V8JsTsResult::success(code, source_map),
            Err(error) => V8JsTsResult::error(error),
        }
    }));
    match result {
        Ok(result) => Box::into_raw(Box::new(result)),
        Err(_) => Box::into_raw(Box::new(V8JsTsResult::error(
            "Oxc transform panicked".to_string(),
        ))),
    }
}

#[no_mangle]
pub unsafe extern "C" fn libram_ts_free_result(result: *mut V8JsTsResult) {
    if result.is_null() {
        return;
    }
    let result = Box::from_raw(result);
    if !result.code.is_null() {
        drop(CString::from_raw(result.code));
    }
    if !result.source_map.is_null() {
        drop(CString::from_raw(result.source_map));
    }
    if !result.error.is_null() {
        drop(CString::from_raw(result.error));
    }
}

#[cfg(test)]
mod tests {
    use super::compile_impl;

    #[test]
    fn transforms_ts_and_decorators() {
        let source = r#"
import { Node } from "godot";

@tool
export default class Player extends Node {
  @Export({
    type: "float",
    default: 60,
    hint: "range",
    hint_string: "0,200,1",
  })
  speed: number = 60;
}
"#;
        let (code, map) = compile_impl("res://tests/player.ts", source).expect("compile");
        println!("CODE:\n{code}");
        println!("MAP:\n{map}");
        assert!(code.contains("Player.tool = true"));
        assert!(code.contains("Player.properties = Object.assign"));
        assert!(!code.contains("@tool"));
        assert!(!code.contains("@Export"));
    }

    #[test]
    fn infers_type_and_default_for_bare_export() {
        let source = r#"
import { Node } from "godot";

export default class TestNode extends Node {
  @bind
  private number: number = 0;
}
"#;
        let (code, _) = compile_impl("res://tests/test_node.ts", source).expect("compile");
        println!("INFER CODE:\n{code}");
        assert!(code.contains("\"type\": \"float\""));
        assert!(code.contains("\"default\": 0"));
    }

    #[test]
    fn transforms_signal_field_initializer() {
        let source = r#"
import { Node } from "godot";

export default class TestNode extends Node {
  readonly test_signal = godot.signal<(value: string) => void>();
}
"#;
        let (code, _) = compile_impl("res://tests/test_node.ts", source).expect("compile");
        println!("SIGNAL FIELD CODE:\n{code}");
        assert!(code.contains("TestNode.signals = Object.assign"));
        assert!(code.contains("\"test_signal\": {}"));
    }

}

#[no_mangle]
pub extern "C" fn libram_ts_map_location(
    source_map: *const c_char,
    line: u32,
    column: u32,
    out_line: *mut u32,
    out_column: *mut u32,
) -> i32 {
    if source_map.is_null() || out_line.is_null() || out_column.is_null() {
        return 0;
    }
    let json = unsafe { CStr::from_ptr(source_map) }.to_string_lossy();
    let Ok(source_map) = SourceMap::from_json_string(&json) else {
        return 0;
    };
    let lookup_table = source_map.generate_lookup_table();
    let token = source_map
        .lookup_token(&lookup_table, line, column)
        .or_else(|| source_map.lookup_token_approx(&lookup_table, line, column));
    let Some(token) = token else {
        return 0;
    };
    unsafe {
        *out_line = token.get_src_line();
        *out_column = token.get_src_col();
    }
    1
}
