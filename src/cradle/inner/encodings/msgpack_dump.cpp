#include <ostream>
#include <string>

#include <fmt/format.h>

#include <cradle/inner/encodings/msgpack_dump.h>

namespace cradle {

namespace {

std::string
make_indent(int indent)
{
    return std::string(indent, ' ');
}

} // namespace

// Note: incomplete implementation, does not cover all types
void
dump_msgpack_object(
    std::ostream& os, msgpack::object const& msgpack_obj, int indent)
{
    switch (msgpack_obj.type)
    {
        case msgpack::type::POSITIVE_INTEGER:
            os << fmt::format("POSITIVE_INTEGER {}\n", msgpack_obj.via.u64);
            break;
        case msgpack::type::ARRAY: {
            int size = static_cast<int>(msgpack_obj.via.array.size);
            os << fmt::format("ARRAY size {}\n", size);
            for (int i = 0; i < size; ++i)
            {
                int child_indent = indent + 4;
                os << fmt::format("{}[{}] ", make_indent(child_indent), i);
                dump_msgpack_object(
                    os, msgpack_obj.via.array.ptr[i], child_indent);
            }
        }
        break;
        case msgpack::type::STR: {
            int size = static_cast<int>(msgpack_obj.via.str.size);
            os << fmt::format(
                "STR size {} \"{}\"\n",
                size,
                std::string(msgpack_obj.via.str.ptr, size));
        }
        break;
        //Jing add other cases for testing purposes
        case msgpack::type::NEGATIVE_INTEGER:
            os << fmt::format("NEGATIVE_INTEGER {}\n", msgpack_obj.via.i64);
            break;
         case msgpack::type::FLOAT:
            os << fmt::format("FLOAT {}\n", msgpack_obj.via.f64);
            break;
        case msgpack::type::BIN: {
            int size = static_cast<int>(msgpack_obj.via.bin.size);
            os << fmt::format("BIN size {}\n", size);
        }
        break;
        case msgpack::type::BOOLEAN:
            os << fmt::format("BOOLEAN {}\n", msgpack_obj.via.boolean);
            break;
        case msgpack::type::NIL:
            os << "NIL\n";
            break;
        case msgpack::type::MAP: {
            int size = static_cast<int>(msgpack_obj.via.map.size);
            os << fmt::format("MAP size {}\n", size);
            for (int i = 0; i < size; ++i)
            {
                int child_indent = indent + 4;
                os << fmt::format("{}[{}] key: ", make_indent(child_indent), i);
                dump_msgpack_object(
                    os, msgpack_obj.via.map.ptr[i].key, child_indent);
                os << fmt::format("{}    value: ", make_indent(child_indent));
                dump_msgpack_object(
                    os, msgpack_obj.via.map.ptr[i].val, child_indent);
            }
        }
        break;
        case msgpack::type::EXT:
            os << fmt::format(
                "EXT type {} size {}\n",
                static_cast<int>(msgpack_obj.via.ext.type()),
                msgpack_obj.via.ext.size);
            break;
            
        default:
            os << fmt::format(
                "UNKNOWN type {}\n", static_cast<int>(msgpack_obj.type));
            break;
    }
}

} // namespace cradle
