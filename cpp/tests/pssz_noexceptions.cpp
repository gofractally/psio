#include <psio/pssz_view.hpp>
struct Old { std::string name; };PSIO_REFLECT(Old,name)
struct New { std::string name; std::optional<std::string> extra; };PSIO_REFLECT(New,name,extra)
struct CheckedBadSize { std::size_t reported; std::size_t actual; };
struct CheckedBadSizeCodec {
 static std::size_t packsize(const CheckedBadSize& value) { return value.reported; }
 static void encode(const CheckedBadSize& value,std::vector<char>& bytes) { bytes.insert(bytes.end(),value.actual,'b'); }
 static CheckedBadSize decode(std::span<const char>) { return {}; }
 static psio::codec_status validate(std::span<const char>) { return psio::codec_ok(); }
 static psio::codec_status validate_strict(std::span<const char>) { return psio::codec_ok(); }
};
PSIO_ADAPTER(CheckedBadSize,psio::binary_category,CheckedBadSizeCodec)
int main() {
 auto bytes=psio::encode(psio::pssz8{},New{"a","b"});Old old;bool unknown=false;
 auto status=psio::decode_pssz_checked(psio::pssz8{},bytes,old,unknown);
 if(!status.ok() || !unknown || old.name!="a") return 1;
 std::optional<psio::view<Old,psio::pssz8,psio::storage::const_borrow>> view;
 status=psio::validated_pssz_view<Old>(psio::pssz8{},bytes,view,unknown);
 if(!status.ok() || !view || view->get<0>().view_()!="a") return 2;
 std::vector<char> output{'x'};
 status=psio::encode_pssz_checked(psio::pssz8{},std::string(1,char(0xff)),output);
 if(status.ok() || output!=std::vector<char>{'x'}) return 4;
 status=psio::encode_pssz_checked(psio::pssz8{},std::vector<std::string>{std::string(256,'a'),"b"},output);
 if(status.ok() || output!=std::vector<char>{'x'}) return 5;
 status=psio::encode_pssz_checked(psio::pssz8{},New{"a","b"},output);
 if(!status.ok() || output.size()!=7) return 6;
 std::vector<char> sentinel{'x'};
 status=psio::encode_pssz_checked(psio::pssz8{},CheckedBadSize{2,1},sentinel);
 if(status.ok() || sentinel!=std::vector<char>{'x'}) return 7;
 status=psio::encode_pssz_checked(psio::pssz8{},CheckedBadSize{1,2},sentinel);
 if(status.ok() || sentinel!=std::vector<char>{'x'}) return 8;
 psio::bounded<std::uint32_t,1> bounded;
 bounded.storage().push_back(1);bounded.storage().push_back(2);
 status=psio::encode_pssz_checked(psio::pssz8{},bounded,sentinel);
 if(status.ok() || sentinel!=std::vector<char>{'x'}) return 9;
 psio::bitlist<8> bits;bits.push_back(false);std::vector<char> bit_bytes;
 status=psio::encode_pssz_checked(psio::pssz8{},bits,bit_bytes);
 if(!status.ok()) return 10;
 psio::bitlist<8> decoded_bits;status=psio::decode_pssz_checked(psio::pssz8{},bit_bytes,decoded_bits,unknown);
 if(!status.ok() || decoded_bits.size()!=1 || decoded_bits.test(0)) return 11;
 auto exact=psio::validate_strict<New>(psio::pssz8{},bytes);
 return exact.ok()?0:3;
}
