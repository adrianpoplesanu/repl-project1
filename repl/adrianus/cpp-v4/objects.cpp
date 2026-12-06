#include "objects.h"
#include "gc.h"
#include "environment.h"
#include "vm/objects.h"
#include "listobject.cpp"
#include <sstream>
#include <algorithm>
#include <vector>

#define VERBOSE_MEMORY_CLEANUP 0

namespace {

std::vector<const HashPair*> sorted_hash_pairs_for_display(
    const std::unordered_map<std::string, HashPair>& hash_pairs) {
    std::vector<const HashPair*> entries;
    entries.reserve(hash_pairs.size());
    for (const std::pair<const std::string, HashPair>& it : hash_pairs) {
        entries.push_back(&it.second);
    }
    std::sort(entries.begin(), entries.end(),
              [](const HashPair* left, const HashPair* right) {
                  return locals_name_display_order(left->key->repr(), right->key->repr());
              });
    return entries;
}

} // namespace

std::unordered_map<Ad_Object_Type, std::string> object_type_map = {
        {OBJ_NULL, "NULL"},
        {OBJ_INT, "INTEGER"},
        {OBJ_FLOAT, "FLOAT"},
        {OBJ_BOOL, "BOOLEAN"},
        {OBJ_STRING, "STRING"},
        {OBJ_RETURN_VALUE, "RETURN_VALUE"},
        {OBJ_FUNCTION, "FUNCTION"},
        {OBJ_ERROR, "ERROR"},
        {OBJ_BUILTIN, "BUILTIN"},
        {OBJ_SIGNAL, "SIGNAL"},
        {OBJ_LIST, "LIST"},
        {OBJ_HASH, "HASH"},
        {OBJ_CLASS, "CLASS"},
        {OBJ_INSTANCE, "INSTANCE"},
        {OBJ_FILE, "FILE"},
        {OBJ_SOCKET, "SOCKET"},
        {OBJ_THREAD, "THREAD"},
        {OBJ_TASK, "TASK"},
        {OBJ_BREAK, "BREAK"},
        {OBJ_CONTINUE, "CONTINUE"},
        {OBJ_COMPILED_FUNCTION, "COMPILED_FUNCTION"},
        {OBJ_CLOSURE, "CLOSURE"},
        {OBJ_COMPILED_CLASS, "COMPILED_CLASS"},
        {OBJ_COMPILED_INSTANCE, "COMPILED_INSTANCE"},
        {OBJ_BOUND_METHOD, "BOUND_METHOD"},
        {OBJ_RUNTIME_BOUND_METHOD, "RUNTIME_BOUND_METHOD"}
};

Ad_Null_Object NULLOBJECT;

std::string Ad_Object::Inspect() {
    std::cout << "not implemented Inspect() in subclass\n";
    return "not implemented Inspect() in subclass\n";
}

std::string Ad_Object::repr() {
    std::cout << "not implemented repl() in subclass\n";
    return "not implemented repl() in subclass\n";
}

void Ad_Object::Print() {
    std::cout << "not implemented Print() in subclass\n";
}

Ad_Object_Type Ad_Object::Type() {
    std::cout << "not implemented Type() in subclass\n";
    return OBJ_NULL;
}

std::string Ad_Object::Hash() {
    return "not implementd Hash() in subclass";
}

Ad_Object* Ad_Object::copy(GarbageCollector *gc) {
    std::cout << "ERROR: copy() not implementend for this type of object: " << object_type_map[type] << "\n";
    return NULL;
}

Ad_Null_Object::Ad_Null_Object() {
    type = OBJ_NULL;
    ref_count = 0;
    marked = false;
}

Ad_Null_Object::~Ad_Null_Object() {
    // nothind to do here, type and ref_count are automatically deallocated (because they are not pointers)
}

std::string Ad_Null_Object::Inspect() {
    return "null";
}

std::string Ad_Null_Object::repr() {
    return "null";
}

void Ad_Null_Object::Print() {
    std::cout << "NullObject";
}

Ad_Object_Type Ad_Null_Object::Type() {
   return type;
}

std::string Ad_Null_Object::Hash() {
    return object_type_map[type] + Inspect();
}

Ad_Integer_Object::Ad_Integer_Object() {
    type = OBJ_INT;
    ref_count = 0;
    marked = false;
    interned = false;
    value = 0;
}

Ad_Integer_Object::Ad_Integer_Object(int v) {
    type = OBJ_INT;
    ref_count = 0;
    marked = false;
    interned = false;
    value = v;
}

namespace {

struct SmallIntTable {
    Ad_Integer_Object slots[kSmallIntMax - kSmallIntMin + 1];

    SmallIntTable() {
        for (int v = kSmallIntMin; v <= kSmallIntMax; ++v) {
            Ad_Integer_Object& slot = slots[v - kSmallIntMin];
            slot.type = OBJ_INT;
            slot.value = v;
            slot.interned = true;
            slot.ref_count = 0;
            slot.next = nullptr;
            slot.prev = nullptr;
        }
    }
};

SmallIntTable& small_int_table() {
    static SmallIntTable table;
    return table;
}

} // namespace

namespace {

thread_local std::vector<Ad_Object*>* g_int_freelist = nullptr;
thread_local bool g_recycle_integers = false;
constexpr size_t kIntFreelistCap = 8192;

} // namespace

bool ad_exchange_integer_recycle(bool enabled) {
    const bool previous = g_recycle_integers;
    g_recycle_integers = enabled;
    return previous;
}

std::vector<Ad_Object*>* ad_exchange_integer_freelist(std::vector<Ad_Object*>* freelist) {
    std::vector<Ad_Object*>* previous = g_int_freelist;
    g_int_freelist = freelist;
    return previous;
}

Ad_Integer_Object* ad_make_integer(GarbageCollector* gc, int value) {
    if (value >= kSmallIntMin && value <= kSmallIntMax) {
        return &small_int_table().slots[value - kSmallIntMin];
    }
    Ad_Integer_Object* obj = nullptr;
    if (gc != nullptr && !gc->integer_freelist.empty()) {
        obj = static_cast<Ad_Integer_Object*>(gc->integer_freelist.back());
        gc->integer_freelist.pop_back();
        obj->type = OBJ_INT;
        obj->value = value;
        obj->interned = false;
        obj->ref_count = 0;
        obj->marked = false;
        obj->next = nullptr;
        obj->prev = nullptr;
    } else {
        obj = new Ad_Integer_Object(value);
    }
    if (gc != nullptr) {
        gc->addObject(obj);
    }
    return obj;
}

Ad_Integer_Object::~Ad_Integer_Object() {
    // nothing to free here: type, ref_count and value are not pointers
}

std::string Ad_Integer_Object::Inspect() {
    std::string out = "";
    out = std::to_string(value);
    return out;
}

std::string Ad_Integer_Object::repr() {
    return std::to_string(value);
}

void Ad_Integer_Object::Print() {
    std::cout << value;
}

Ad_Object_Type Ad_Integer_Object::Type() {
    return type;
}

std::string Ad_Integer_Object::Hash() {
    return object_type_map[type] + Inspect();
}

Ad_Object* Ad_Integer_Object::copy(GarbageCollector *gc) {
    return ad_make_integer(gc, value);
}

Ad_Float_Object::Ad_Float_Object() {
    type = OBJ_FLOAT;
    ref_count = 0;
    marked = false;
}

Ad_Float_Object::Ad_Float_Object(float v) {
    type = OBJ_FLOAT;
    ref_count = 0;
    marked = false;
    value = v;
}

Ad_Float_Object::~Ad_Float_Object() {
    // nothing to free here: type, ref_count and value are not pointers
}

std::string Ad_Float_Object::Inspect() {
    std::string out = "";
    out = std::to_string(value);
    return out;
}

std::string Ad_Float_Object::repr() {
    return std::to_string(value);
}

void Ad_Float_Object::Print() {
    std::cout << value;
}

Ad_Object_Type Ad_Float_Object::Type() {
    return type;
}

std::string Ad_Float_Object::Hash() {
    return object_type_map[type] + Inspect();
}

Ad_Object* Ad_Float_Object::copy(GarbageCollector *gc) {
    Ad_Float_Object* new_object = new Ad_Float_Object(value);
    gc->addObject(new_object);
    return new_object;
}

Ad_ReturnValue_Object::Ad_ReturnValue_Object() {
    type = OBJ_RETURN_VALUE;
    ref_count = 0;
    marked = false;
}

Ad_ReturnValue_Object::~Ad_ReturnValue_Object() {
    //free_Ad_Object_memory(value);
}

std::string Ad_ReturnValue_Object::Inspect() {
    // TODO: fix this
    //return "todo: implement inspect in Ad_ReturnValue_Object";
    //std::string out = "";
    //out = value->Inspect();
    //return out;
    return "WARNING: return outside function";
}

std::string Ad_ReturnValue_Object::repr() {
    return "WARNING: return outside function";
}

void Ad_ReturnValue_Object::Print() {
    std::cout << value;
}

Ad_Object_Type Ad_ReturnValue_Object::Type() {
    return type;
}

std::string Ad_ReturnValue_Object::Hash() {
    return object_type_map[type] + Inspect();
}

Ad_Boolean_Object::Ad_Boolean_Object() {
    type = OBJ_BOOL;
    ref_count = 0;
    marked = false;
}

Ad_Boolean_Object::Ad_Boolean_Object(bool v) {
    type = OBJ_BOOL;
    ref_count = 0;
    marked = false;
    value = v;
}

std::string Ad_Boolean_Object::Inspect() {
    std::string out = "";
    if (value) {
        out = "true"; // this needs to be the token literal for true, i should do: out = token_type_map[TT_TRUE] and lower it
    } else {
        out = "false"; // this needs to be the token literal for false, i should do: out = token_type_map[TT_FALSE] and lower it
    }
    return out;
}

std::string Ad_Boolean_Object::repr() {
    if (value) return "true";
    return "false";
}

void Ad_Boolean_Object::Print() {
    std::cout << value;
}

Ad_Object_Type Ad_Boolean_Object::Type() {
    return type;
}

std::string Ad_Boolean_Object::Hash() {
    return object_type_map[type] + Inspect();
}

Ad_Function_Object::Ad_Function_Object() {
    type = OBJ_FUNCTION;
    ref_count = 0;
    marked = false;
    is_async = false;
}

Ad_Function_Object::Ad_Function_Object(std::vector<Ad_AST_Node*> p, Ad_AST_Node* b, Environment* e) {
    type = OBJ_FUNCTION;
    ref_count = 0;
    marked = false;
    is_async = false;
    params = p;
    body = b;
    env = e;

    if (body) {
        Ad_INCREF(body);
    }
    for (std::vector<Ad_AST_Node*>::iterator it = params.begin() ; it != params.end(); ++it) {
        Ad_AST_Node *obj = *it;
        Ad_INCREF(obj);
    }
}

Ad_Function_Object::Ad_Function_Object(std::vector<Ad_AST_Node*> p, std::vector<Ad_AST_Node*> dp, Ad_AST_Node* b, Environment* e) {
    type = OBJ_FUNCTION;
    ref_count = 0;
    marked = false;
    is_async = false;
    params = p;
    default_params = dp;
    body = b;
    env = e;

    if (body) {
        Ad_INCREF(body);
    }
    for (std::vector<Ad_AST_Node*>::iterator it = params.begin() ; it != params.end(); ++it) {
        Ad_AST_Node *obj = *it;
        Ad_INCREF(obj);
    }
    for (std::vector<Ad_AST_Node*>::iterator it = default_params.begin() ; it != default_params.end(); ++it) {
        Ad_AST_Node *obj = *it;
        Ad_INCREF(obj);
    }
}

Ad_Function_Object::~Ad_Function_Object() {
    if (body) {
        Ad_DECREF(body);
        free_Ad_AST_Node_memory(body);
    }
    for (std::vector<Ad_AST_Node*>::iterator it = params.begin() ; it != params.end(); ++it) {
        Ad_AST_Node *obj = *it;
        Ad_DECREF(obj);
        free_Ad_AST_Node_memory(obj);
    }
    for (std::vector<Ad_AST_Node*>::iterator it = default_params.begin() ; it != default_params.end(); ++it) {
        Ad_AST_Node *obj = *it;
        Ad_DECREF(obj);
        free_Ad_AST_Node_memory(obj);
    }
    //Ad_DECREF(env);
}

std::string Ad_Function_Object::Inspect() {
    std::stringstream ss;
    ss << std::hex << this;
    return "<function at memory address: " + ss.str() + ">";
}

std::string Ad_Function_Object::repr() {
    std::stringstream ss;
    ss << std::hex << this;
    return "<function at memory address: " + ss.str() + ">";
}

void Ad_Function_Object::Print() {
    std::cout << "todo: implement Print in Ad_Function_Object\n";
}

Ad_Object_Type Ad_Function_Object::Type() {
    return type;
}

std::string Ad_Function_Object::Hash() {
    return object_type_map[type] + Inspect();;
}

Ad_Object* Ad_Function_Object::copy(GarbageCollector *gc) {
    std::cout << "copiez o functie\n";
    std::vector<Ad_AST_Node*> copied_params;
    for (std::vector<Ad_AST_Node*>::iterator it = params.begin() ; it != params.end(); ++it) {
        Ad_AST_Node *new_ast_node = (*it)->copy();
        copied_params.push_back(new_ast_node);
    }
    //Ad_Function_Object *result = new Ad_Function_Object(copied_params, body->copy(), env->copy(gc));
    Ad_Function_Object *result = new Ad_Function_Object(copied_params, body->copy(), env);
    result->is_async = is_async;
    gc->addObject(result);
    return result;
    //return NULL;
}

Ad_String_Object::Ad_String_Object() {
    type = OBJ_STRING;
    ref_count = 0;
    marked = false;
}

Ad_String_Object::Ad_String_Object(std::string val) {
    type = OBJ_STRING;
    ref_count = 0;
    marked = false;
    value = val;
}

std::string Ad_String_Object::Inspect() {
    return "'" + value + "'";
}

std::string Ad_String_Object::repr() {
    return value;
}

void Ad_String_Object::Print() {
    std::cout << "todo Ad string Print()";
}

Ad_Object_Type Ad_String_Object::Type() {
    return type;
}

std::string Ad_String_Object::Hash() {
    return object_type_map[type] + Inspect();
}

Ad_Object* Ad_String_Object::copy(GarbageCollector *gc) {
    Ad_String_Object* result = new Ad_String_Object(value);
    gc->addObject(result);
    return result;
}

Ad_Error_Object::Ad_Error_Object() {
    type = OBJ_ERROR;
    ref_count = 0;
    marked = false;
}

Ad_Error_Object::Ad_Error_Object(std::string m) {
    type = OBJ_ERROR;
    ref_count = 0;
    marked = false;
    message = m;
}

std::string Ad_Error_Object::Inspect() {
    std::string out;
    out = "ERROR: " + message;
    return out;
}

std::string Ad_Error_Object::repr() {
    return "ERROR: " + message;
}

void Ad_Error_Object::Print() {
    std::cout << message;
}

Ad_Object_Type Ad_Error_Object::Type() {
    return type;
}

std::string Ad_Error_Object::Hash() {
    return object_type_map[type] + Inspect();
}

Ad_Builtin_Object::Ad_Builtin_Object() {
    type = OBJ_BUILTIN;
    ref_count = 0;
    marked = false;
}

Ad_Builtin_Object::Ad_Builtin_Object(BuiltinFunction bf) {
    type = OBJ_BUILTIN;
    ref_count = 0;
    marked = false;
    builtin_function = bf;
}

Ad_Builtin_Object::Ad_Builtin_Object(BuiltinFunction bf, std::vector<int> anoa) {
    type = OBJ_BUILTIN;
    ref_count = 0;
    marked = false;
    builtin_function = bf;
    acceptedNumbersOfArguments = anoa;
}

Ad_Builtin_Object::~Ad_Builtin_Object() {

}

std::string Ad_Builtin_Object::Inspect() {
    std::stringstream ss;
    ss << std::hex << this;
    return "<built-in at memory address: " + ss.str() + ">";
}

std::string Ad_Builtin_Object::repr() {
    std::stringstream ss;
    ss << std::hex << this;
    return "<built-in at memory address: " + ss.str() + ">";
}

void Ad_Builtin_Object::Print() {
    std::cout << "todo: implement Ad_Builtin_Object::Print()\n";
}

Ad_Object_Type Ad_Builtin_Object::Type() {
    return type;
}

std::string Ad_Builtin_Object::Hash() {
    return object_type_map[type] + Inspect();
}

Ad_Signal_Object::Ad_Signal_Object() {
    type = OBJ_SIGNAL;
    ref_count = 0;
    marked = false;
}

std::string Ad_Signal_Object::Inspect() {
    std::stringstream ss;
    ss << std::hex << this;
    return "<signal object at address: " + ss.str() + ">";
}

void Ad_Signal_Object::Print() {
    std::cout << "todo: implement Print in Ad_Signal_Object";
}

Ad_Object_Type Ad_Signal_Object::Type() {
    return type;
}

std::string Ad_Signal_Object::Hash() {
    return object_type_map[type] + Inspect();
}

std::string Ad_Signal_Object::repr() {
    return object_type_map[type] + Inspect();
}

Ad_List_Object::Ad_List_Object() {
    type = OBJ_LIST;
    ref_count = 0;
    marked = false;
    //elements = new Ad_List();
}

Ad_List_Object::Ad_List_Object(std::vector<Ad_Object*> e) {
    type = OBJ_LIST;
    ref_count = 0;
    marked = false;
    elements = e;
}

Ad_List_Object::~Ad_List_Object() {
    for (std::vector<Ad_Object*>::iterator it = elements.begin() ; it != elements.end(); ++it) {
        Ad_Object* obj = *it;
        //Ad_DECREF(obj);
        // TODO: mark and sweep cleanup
        //free_Ad_Object_memory(obj);
    }
}

std::string Ad_List_Object::Inspect() {
    std::string out = "[";
    int idx = 0;
    for (std::vector<Ad_Object*>::iterator it = elements.begin() ; it != elements.end(); ++it) {
        Ad_Object *obj = *it;
        if (idx++ > 0) out += ", ";
        out += obj->Inspect();
    }
    out += "]";
    return out;
}

std::string Ad_List_Object::repr() {
    std::string out = "[";
    int idx = 0;
    for (std::vector<Ad_Object*>::iterator it = elements.begin() ; it != elements.end(); ++it) {
        Ad_Object *obj = *it;
        if (idx++ > 0) out += ", ";
        out += obj->Inspect();
    }
    out += "]";
    return out;
}

void Ad_List_Object::Print() {
    //std::cout << elements->Inspect();
}

Ad_Object_Type Ad_List_Object::Type() {
    return type;
}

std::string Ad_List_Object::Hash() {
    return object_type_map[type] + Inspect();
}

Ad_Object* Ad_List_Object::copy(GarbageCollector *gc) {
    std::vector<Ad_Object*> newElements;
    for (std::vector<Ad_Object*>::iterator it = elements.begin() ; it != elements.end(); ++it) {
        Ad_Object *result = (*it)->copy(gc);
        //gc->addObject(result);
        newElements.push_back(result);
    }

    Ad_List_Object* new_object = new Ad_List_Object(newElements);
    gc->addObject(new_object);
    return new_object;
}

Ad_Hash_Object::Ad_Hash_Object() {
    type = OBJ_HASH;
    ref_count = 0;
    marked = false;
}

Ad_Hash_Object::Ad_Hash_Object(std::unordered_map<std::string, HashPair> p) {
    type = OBJ_HASH;
    ref_count = 0;
    marked = false;
    pairs = p;
}

Ad_Hash_Object::~Ad_Hash_Object() {
    for(std::unordered_map<std::string, HashPair>::iterator it = pairs.begin(); it != pairs.end(); it++) {
        //Ad_DECREF(it->second.key);
        //Ad_DECREF(it->second.value);
        // TODO: mark and sweep cleanup
        //free_Ad_Object_memory(it->second.key);
        //free_Ad_Object_memory(it->second.value);
    }
}

std::string Ad_Hash_Object::Inspect() {
    std::string out = "{";
    bool displayed_first = false;
    for (const HashPair* entry : sorted_hash_pairs_for_display(pairs)) {
        if (displayed_first) out += ", ";
        else displayed_first = true;
        out += entry->key->Inspect() + ": " + entry->value->Inspect();
    }
    out += "}";
    return out;
}

std::string Ad_Hash_Object::repr() {
    std::string out = "{";
    bool displayed_first = false;
    for (const HashPair* entry : sorted_hash_pairs_for_display(pairs)) {
        if (displayed_first) out += ", ";
        else displayed_first = true;
        out += entry->key->Inspect() + ": " + entry->value->Inspect();
    }
    out += "}";
    return out;
}

void Ad_Hash_Object::Print() {
    std::cout << "todo: implement Print() in Ad_Hash_Object\n";
}

Ad_Object_Type Ad_Hash_Object::Type() {
    return type;
}

std::string Ad_Hash_Object::Hash() {
    return object_type_map[type] + Inspect();
}

Ad_Object* Ad_Hash_Object::copy(GarbageCollector *gc) {
    std::unordered_map<std::string, HashPair> newPairs;
    for(std::unordered_map<std::string, HashPair>::iterator it = pairs.begin(); it != pairs.end(); it++) {
        std::string key = it->first;
        Ad_Object* k = it->second.GetKey()->copy(gc);
        Ad_Object* v = it->second.GetValue()->copy(gc);
        HashPair hashPair(k, v);
        newPairs.insert(std::make_pair(key, hashPair));
    }

    Ad_Hash_Object* new_object = new Ad_Hash_Object(newPairs);
    gc->addObject(new_object);
    return new_object;
}

Ad_Class_Object::Ad_Class_Object() {
    type = OBJ_CLASS;
    ref_count = 0;
    marked = false;
    attemptASTNodesDeletion = false;
}

Ad_Class_Object::Ad_Class_Object(std::vector<Ad_AST_Node*> m, std::vector<Ad_AST_Node*> a) {
    type = OBJ_CLASS;
    ref_count = 0;
    marked = false;
    attemptASTNodesDeletion = false;
    methods = m;
    for (std::vector<Ad_AST_Node*>::iterator it = methods.begin() ; it != methods.end(); ++it) {
        Ad_AST_Node *node = *it;
        Ad_INCREF(node);
    }
    attributes = a;
    for (std::vector<Ad_AST_Node*>::iterator it = attributes.begin() ; it != attributes.end(); ++it) {
        Ad_AST_Node *node = *it;
        Ad_INCREF(node);
    }
}

Ad_Class_Object::Ad_Class_Object(Ad_AST_Node* n, std::vector<Ad_AST_Node*> m, std::vector<Ad_AST_Node*> a) {
    type = OBJ_CLASS;
    ref_count = 0;
    marked = false;
    attemptASTNodesDeletion = false;
    name = n;
    Ad_INCREF(name);
    methods = m;
    for (std::vector<Ad_AST_Node*>::iterator it = methods.begin(); it != methods.end(); ++it) {
        Ad_AST_Node *node = *it;
        Ad_INCREF(node);
    }
    attributes = a;
    for (std::vector<Ad_AST_Node*>::iterator it = attributes.begin(); it != attributes.end(); ++it) {
        Ad_AST_Node *node = *it;
        Ad_INCREF(node);
    }
}

Ad_Class_Object::Ad_Class_Object(Ad_AST_Node* n, std::vector<Ad_AST_Node*> m, std::vector<Ad_AST_Node*>a, Ad_AST_Node* c) {
    type = OBJ_CLASS;
    ref_count = 0;
    marked = false;
    attemptASTNodesDeletion = false;
    class_ast_node = c;
    Ad_INCREF(class_ast_node);

    name = n;
    Ad_INCREF(name);
    methods = m;
    for (std::vector<Ad_AST_Node*>::iterator it = methods.begin(); it != methods.end(); ++it) {
        Ad_AST_Node *node = *it;
        Ad_INCREF(node);
    }
    attributes = a;
    for (std::vector<Ad_AST_Node*>::iterator it = attributes.begin(); it != attributes.end(); ++it) {
        Ad_AST_Node *node = *it;
        Ad_INCREF(node);
    }
}

Ad_Class_Object::~Ad_Class_Object() {
    //std::cout << "deleting class" << ((Ad_AST_Identifier*)name)->value << "\n";
    //std::cout << is_console_run << "\n";
    //attemptASTNodesDeletion = true;
    Ad_DECREF(class_ast_node);
    if (attemptASTNodesDeletion) {
        free_Ad_AST_Node_memory(class_ast_node);
    }

    // if i deallocate the ast node that references all the methods and attributes ast, do i really need to try and manually free them again?
    for (std::vector<Ad_AST_Node*>::iterator it = methods.begin() ; it != methods.end(); ++it) {
        Ad_AST_Node *node = *it;
        Ad_DECREF(node); // asta merge si e super cool
        if (attemptASTNodesDeletion) {
            free_Ad_AST_Node_memory(node);
        }
    }
    for (std::vector<Ad_AST_Node*>::iterator it = attributes.begin() ; it != attributes.end(); ++it) {
        Ad_AST_Node *node = *it;
        Ad_DECREF(node); // asta merge si e super cool
        if (attemptASTNodesDeletion) {
            free_Ad_AST_Node_memory(node);
        }
    }
}

void Ad_Class_Object::deleteASTNodeFromBootstrapEnvironment() { // this is unused anymore
    // this is just like the destructor, if just does the delete also
    Ad_DECREF(class_ast_node);
    free_Ad_AST_Node_memory(class_ast_node);

    // if i deallocate the ast node that references all the methods and attributes ast, do i really need to try and manually free them again?
    for (std::vector<Ad_AST_Node*>::iterator it = methods.begin() ; it != methods.end(); ++it) {
        Ad_AST_Node *node = *it;
        Ad_DECREF(node); // asta merge si e super cool
        free_Ad_AST_Node_memory(node);
    }
    for (std::vector<Ad_AST_Node*>::iterator it = attributes.begin() ; it != attributes.end(); ++it) {
        Ad_AST_Node *node = *it;
        Ad_DECREF(node); // asta merge si e super cool
        free_Ad_AST_Node_memory(node);
    }
}

std::string Ad_Class_Object::Inspect() {
    std::stringstream ss;
    ss << std::hex << this;
    return "<class object at memory address: " + ss.str() + ">";
}

std::string Ad_Class_Object::repr() {
    std::stringstream ss;
    ss << std::hex << this;
    return "<class object at memory address: " + ss.str() + ">";
}

void Ad_Class_Object::Print() {
    std::cout << "ClassObject\n";
    //std::cout << methods.size();
    //std::cout << attributes.size();
}

Ad_Object_Type Ad_Class_Object::Type() {
    return type;
}

std::string Ad_Class_Object::Hash() {
    return object_type_map[type] + Inspect();
}

Ad_Class_Instance::Ad_Class_Instance() {
    type = OBJ_INSTANCE;
    ref_count = 0;
    marked = false;
}

Ad_Class_Instance::Ad_Class_Instance(Ad_Object* ko, Environment* env) {
    type = OBJ_INSTANCE;
    ref_count = 0;
    marked = false;
    klass_object = ko;
    instance_environment = env;
}

Ad_Class_Instance::Ad_Class_Instance(std::string n, Ad_Object* ko, Environment* env) {
    type = OBJ_INSTANCE;
    ref_count = 0;
    marked = false;
    name = n;
    klass_object = ko;
    instance_environment = env;
}

Ad_Class_Instance::~Ad_Class_Instance() {
    if (instance_environment) {
        //delete instance_environment;
        Ad_DECREF(instance_environment);
    }
}

std::string Ad_Class_Instance::Inspect() {
    std::stringstream ss;
    ss << std::hex << this;
    return "<class instance at memory address: " + ss.str() + ">";
}

std::string Ad_Class_Instance::repr() {
    std::stringstream ss;
    ss << std::hex << this;
    return "<class instance at memory address: " + ss.str() + ">";
}

void Ad_Class_Instance::Print() {
    std::cout << "todo: implement Print() in Ad_Class_Instance\n";
}

Ad_Object_Type Ad_Class_Instance::Type() {
    return type;
}

std::string Ad_Class_Instance::Hash() {
    return object_type_map[type] + Inspect();
}

Ad_Object* Ad_Class_Instance::copy(GarbageCollector *gc) {
    // TODO: verify this
    Ad_Class_Instance *new_obj = new Ad_Class_Instance();
    new_obj->name = name;
	new_obj->klass_object = klass_object;
    new_obj->instance_environment = instance_environment;
	new_obj->inheritFrom = inheritFrom;
    gc->addObject(new_obj);
    return new_obj;
}

Ad_File_Object::Ad_File_Object() {
    type = OBJ_FILE;
    ref_count = 0;
    marked = false;
}

Ad_File_Object::Ad_File_Object(std::string f, std::string o) {
    type = OBJ_FILE;
    ref_count = 0;
    marked = false;
    filename = f;
    _operator = o;
}

Ad_File_Object::~Ad_File_Object() {
    input_descriptor.close();
    output_descriptor.close();
}

std::string Ad_File_Object::Inspect() {
    std::stringstream ss;
    ss << std::hex << this;
    return "<file object at memory address: " + ss.str() + ">";
}

std::string Ad_File_Object::repr() {
    std::stringstream ss;
    ss << std::hex << this;
    return "<file object at memory address: " + ss.str() + ">";
}

void Ad_File_Object::Print() {
    std::cout << "todo: implement Print() in Ad_File_Object\n";
}

Ad_Object_Type Ad_File_Object::Type() {
    return type;
}

std::string Ad_File_Object::Hash() {
    return object_type_map[type] + Inspect();
}

Ad_Break_Object::Ad_Break_Object() {
    type = OBJ_BREAK;
    ref_count = 0;
    marked = false;
}

Ad_Break_Object::~Ad_Break_Object() {

}

std::string Ad_Break_Object::Inspect() {
    return NULL;
}

std::string Ad_Break_Object::repr() {
    return "<break object>";
}

void Ad_Break_Object::Print() {

}

Ad_Object_Type Ad_Break_Object::Type() {
    return type;
}

std::string Ad_Break_Object::Hash() {
    return NULL;
}

Ad_Continue_Object::Ad_Continue_Object() {
    type = OBJ_CONTINUE;
    ref_count = 0;
    marked = false;
}

Ad_Continue_Object::~Ad_Continue_Object() {

}

std::string Ad_Continue_Object::Inspect() {
    return NULL;
}

std::string Ad_Continue_Object::repr() {
    return "<continue object>";
}

void Ad_Continue_Object::Print() {

}

Ad_Object_Type Ad_Continue_Object::Type() {
    return type;
}

std::string Ad_Continue_Object::Hash() {
    return NULL;
}

Ad_Socket_Object::Ad_Socket_Object() {
    type = OBJ_SOCKET;
    ref_count = 0;
    marked = false;
}

/*Ad_Socket_Object::Ad_Socket_Object(std::string n) {
    type = OBJ_SOCKET;
    ref_count = 0;
    marked = false;
    name = n;
}

Ad_Socket_Object::Ad_Socket_Object(std::string n, int p) {
    type = OBJ_SOCKET;
    ref_count = 0;
    marked = false;
    name = n;
    port = p;
}*/

Ad_Socket_Object::Ad_Socket_Object(std::string n, std::string h, int p, bool a, bool f, bool c, bool s) {
    type = OBJ_SOCKET;
    ref_count = 0;
    marked = false;
    name = n;
    host = h;
    port = p;
    isActive = a;
    isForever = f;
    isClient = c;
    isServer = s;
}

Ad_Socket_Object::~Ad_Socket_Object() {
    // nothing to free apart the object itself
    //std::cout << "freeing a socket\n";
}

std::string Ad_Socket_Object::Inspect() {
    std::stringstream ss;
    ss << std::hex << this;
    return "<socket instance at memory address: " + ss.str() + ">";
}

std::string Ad_Socket_Object::repr() {
    std::stringstream ss;
    ss << std::hex << this;
    return "<socket instance at memory address: " + ss.str() + ">";
}

void Ad_Socket_Object::Print() {
    std::cout << "SocketObject\n";
}

Ad_Object_Type Ad_Socket_Object::Type() {
    return type;
}

std::string Ad_Socket_Object::Hash() {
    return object_type_map[type] + Inspect();
}

Ad_Object* Ad_Socket_Object::copy(GarbageCollector *gc) {
    Ad_Socket_Object *new_obj = new Ad_Socket_Object(name, host, port, isActive, isForever, isClient, isServer);
    new_obj->listenfd = listenfd;
    new_obj->connfd = connfd;
    gc->addObject(new_obj);
    return new_obj;
}

Ad_Thread_Object::Ad_Thread_Object() {
    type = OBJ_THREAD;
    ref_count = 0;
    marked = false;
    callback = NULL;
}

Ad_Thread_Object::~Ad_Thread_Object() {
    // hmm, nothing to do here?
}

std::string Ad_Thread_Object::Inspect() {
    std::stringstream ss;
    ss << std::hex << this;
    return "<thread instance at memory address: " + ss.str() + ">";
}

std::string Ad_Thread_Object::repr() {
    std::stringstream ss;
    ss << std::hex << this;
    return "<thread instance at memory address: " + ss.str() + ">";
}

void Ad_Thread_Object::Print() {
    std::cout << "ThreadObject\n";
}

Ad_Object_Type Ad_Thread_Object::Type() {
    return type;
}

std::string Ad_Thread_Object::Hash() {
    return object_type_map[type] + Inspect();
}

Ad_Object* Ad_Thread_Object::copy(GarbageCollector *gc) {
    Ad_Thread_Object *new_obj = new Ad_Thread_Object();
    new_obj->callback = callback;
    gc->addObject(new_obj);
    return new_obj;
}

Ad_Task_Object::Ad_Task_Object() {
    type = OBJ_TASK;
    ref_count = 0;
    marked = false;
}

std::string Ad_Task_Object::Inspect() {
    return "<task>";
}

std::string Ad_Task_Object::repr() {
    return "<task>";
}

void Ad_Task_Object::Print() {
    std::cout << "TaskObject\n";
}

Ad_Object_Type Ad_Task_Object::Type() {
    return OBJ_TASK;
}

std::string Ad_Task_Object::Hash() {
    return object_type_map[type] + Inspect();
}

Ad_Object* Ad_Task_Object::copy(GarbageCollector* gc) {
    (void)gc;
    return nullptr;
}

/*void Ad_INCREF(Ad_Object* obj) {
    if (obj) {
        obj->ref_count++;
    }
}

void Ad_DECREF(Ad_Object* obj) {
    if (obj) {
        obj->ref_count--;
    }
}*/

void free_Ad_Object_memory(Ad_Object* obj) {
    //return;
    //return; // cu asta am testat ca se marcheaza corect obiectele care trebuie sweep-uite
    if (obj == NULL || obj == &NULLOBJECT) {
        return;
    }
    if (object_type_map.find(obj->type) == object_type_map.end()) {
        return;
    }
    //if (obj->ref_count > 0) return; // no more of this nonsense
    if (VERBOSE_MEMORY_CLEANUP) {
        std::cout << "freeing up some memory\n";
    }
    if (obj) {
        switch(obj->type) {
            case OBJ_NULL:
                if (!((Ad_Null_Object*)obj)->permanent) {
                    delete ((Ad_Null_Object*)obj);
                }
            break;
            case OBJ_INT:
                if (!((Ad_Integer_Object*)obj)->interned) {
                    if (g_recycle_integers && g_int_freelist != nullptr &&
                        g_int_freelist->size() < kIntFreelistCap) {
                        obj->next = nullptr;
                        obj->prev = nullptr;
                        g_int_freelist->push_back(obj);
                    } else {
                        delete ((Ad_Integer_Object*)obj);
                    }
                }
            break;
            case OBJ_BOOL:
                if (!((Ad_Boolean_Object*)obj)->permanent) {
                    delete ((Ad_Boolean_Object*)obj);
                }
            break;
            case OBJ_STRING:
                delete ((Ad_String_Object*)obj);
            break;
            case OBJ_RETURN_VALUE:
                delete ((Ad_ReturnValue_Object*)obj);
            break;
            case OBJ_FUNCTION:
                delete ((Ad_Function_Object*)obj);
            break;
            case OBJ_ERROR:
                delete ((Ad_Error_Object*)obj);
            break;
            case OBJ_BUILTIN:
                delete ((Ad_Builtin_Object*)obj);
            break;
            case OBJ_SIGNAL:
                delete ((Ad_Signal_Object*)obj);
            break;
            case OBJ_LIST:
                delete ((Ad_List_Object*)obj);
            break;
            case OBJ_HASH:
                delete ((Ad_Hash_Object*)obj);
            break;
            case OBJ_CLASS:
                delete (Ad_Class_Object*) obj;
            break;
            case OBJ_INSTANCE:
                delete (Ad_Class_Instance*) obj;
            break;
            case OBJ_FILE:
                delete (Ad_File_Object*) obj;
            break;
            case OBJ_BREAK:
                delete (Ad_Break_Object*) obj;
            break;
            case OBJ_CONTINUE:
                delete (Ad_Continue_Object*) obj;
            break;
            case OBJ_SOCKET:
                delete (Ad_Socket_Object*) obj;
            break;
            case OBJ_THREAD:
                delete (Ad_Thread_Object*) obj;
            break;
            case OBJ_TASK:
                delete (Ad_Task_Object*) obj;
            break;
            case OBJ_FLOAT:
                delete (Ad_Float_Object*) obj;
            break;
            case OBJ_COMPILED_FUNCTION: {
                auto* fn = static_cast<AdCompiledFunction*>(obj);
                if (fn->instructions != nullptr) {
                    delete fn->instructions;
                }
                delete fn;
            }
            break;
            case OBJ_CLOSURE: {
                auto* closure = static_cast<AdClosureObject*>(obj);
                if (closure->fn != nullptr && closure->owns_fn) {
                    if (closure->fn->instructions != nullptr) {
                        delete closure->fn->instructions;
                    }
                    delete closure->fn;
                }
                delete closure;
            }
            break;
            case OBJ_COMPILED_CLASS: {
                auto* klass = static_cast<AdCompiledClass*>(obj);
                for (const auto& entry : klass->methods) {
                    if (entry.second != nullptr) {
                        if (entry.second->fn != nullptr) {
                            if (entry.second->fn->instructions != nullptr) {
                                delete entry.second->fn->instructions;
                            }
                            delete entry.second->fn;
                        }
                        delete entry.second;
                    }
                }
                for (AdCompiledFunction* initializer : klass->field_initializers) {
                    if (initializer != nullptr) {
                        if (initializer->instructions != nullptr) {
                            delete initializer->instructions;
                        }
                        delete initializer;
                    }
                }
                delete klass;
            }
            break;
            case OBJ_COMPILED_INSTANCE:
                delete static_cast<AdCompiledInstance*>(obj);
            break;
            case OBJ_BOUND_METHOD:
                delete static_cast<AdBoundMethod*>(obj);
            break;
            case OBJ_RUNTIME_BOUND_METHOD:
                delete static_cast<AdRuntimeBoundMethod*>(obj);
            break;
            default:
                std::cerr << "MEMORY ERROR!!! object type=" << static_cast<int>(obj->type) << "\n";
            break;
        }
    }
}

void print_Ad_Object(Ad_Object* obj) {
    if (obj == NULL) {
        std::cout << "oops... something went wrong";
        return;
    }
    switch(obj->type) {
        case OBJ_NULL:
            std::cout << "null\n";
        break;
        case OBJ_INT:
            std::cout << ((Ad_Integer_Object*)obj)->value << "\n";
        break;
        case OBJ_BOOL:
            std::cout << ((Ad_Boolean_Object*)obj)->value << "\n";
        break;
        case OBJ_STRING:
            std::cout << ((Ad_String_Object*)obj)->value << "\n";
        break;
        case OBJ_RETURN_VALUE:
            std::cout << ((Ad_ReturnValue_Object*)obj)->value << "\n";
        break;
        case OBJ_FUNCTION:
            std::cout << "Function object\n";
        break;
        case OBJ_ERROR:
            std::cout << "error object\n";
        break;
        case OBJ_BUILTIN:
            std::cout << "builtin object\n";
        break;
        case OBJ_SIGNAL:
            std::cout << "signal object\n";
        break;
        case OBJ_CLASS:
            std::cout << "class object\n";
        break;
        case OBJ_INSTANCE:
            std::cout << "class instance\n";
        break;
        case OBJ_FILE:
            std::cout << "file object\n";
        break;
        default:
            std::cout << "no print implmentation for this object type";
        break;
    }
}
