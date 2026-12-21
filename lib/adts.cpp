#include "adts.h"

#include "bitstream.h"

#include <cstdlib>
#include <cstring>
#include <sstream>

namespace aac{
  adts::adts(){
    data = NULL;
    len = 0;
  }

  adts::adts(const char *_data, unsigned long _len){
    len = _len;
    data = (char *)malloc(len);
    memcpy(data, _data, len);
  }

  bool adts::sameHeader(const adts &rhs) const{
    if (!rhs || !*this){return false;}
    return (getAACProfile() == rhs.getAACProfile() && getFrequencyIndex() == rhs.getFrequencyIndex() &&
            getChannelConfig() == rhs.getChannelConfig());
  }

  adts::adts(const adts &rhs){
    data = NULL;
    len = 0;
    *this = rhs;
  }

  adts &adts::operator=(const adts &rhs){
    if (data){free(data);}
    len = rhs.len;
    data = (char *)malloc(len);
    memcpy(data, rhs.data, len);
    return *this;
  }

  adts::~adts(){
    if (data){free(data);}
  }

  unsigned long adts::getAACProfile() const{
    if (!data || !len){return 0;}
    return ((data[2] >> 6) & 0x03) + 1;
  }

  unsigned long adts::getFrequencyIndex() const{
    if (!data || !len){return 0;}
    return ((data[2] >> 2) & 0x0F);
  }

  unsigned long adts::getFrequency() const{
    if (!data || len < 3){return 0;}
    switch (getFrequencyIndex()){
    case 0: return 96000; break;
    case 1: return 88200; break;
    case 2: return 64000; break;
    case 3: return 48000; break;
    case 4: return 44100; break;
    case 5: return 32000; break;
    case 6: return 24000; break;
    case 7: return 22050; break;
    case 8: return 16000; break;
    case 9: return 12000; break;
    case 10: return 11025; break;
    case 11: return 8000; break;
    case 12: return 7350; break;
    default: return 0; break;
    }
  }

  unsigned long adts::getChannelConfig() const{
    if (!data || !len){return 0;}
    return ((data[2] & 0x01) << 2) | ((data[3] >> 6) & 0x03);
  }

  unsigned long adts::getChannelCount() const{
    if (!data || !len){return 0;}
    return (getChannelConfig() == 7 ? 8 : getChannelConfig());
  }

  unsigned long adts::getHeaderSize() const{
    if (!data || !len){return 0;}
    return (data[1] & 0x01 ? 7 : 9);
  }

  unsigned long adts::getCompleteSize() const{
    if (!data || len < 6){return 0;}
    return (((data[3] & 0x03) << 11) | (data[4] << 3) | ((data[5] >> 5) & 0x07));
  }

  unsigned long adts::getPayloadSize() const{
    unsigned long ret = getCompleteSize();
    if (!ret){return ret;}// catch zero length
    if (ret >= getHeaderSize()){
      ret -= getHeaderSize();
    }else{
      return 0; // catch size less than header size (corrupt data)
    }
    return ret;
  }

  unsigned long adts::getSampleCount() const{
    if (!data || len < 7){return 0;}
    return ((data[6] & 0x03) + 1) * 1024; // Number of samples in this frame * 1024
  }

  char *adts::getPayload(){
    if (!data || !len){return 0;}
    return data + getHeaderSize();
  }
  std::string adts::toPrettyString() const{
    std::stringstream res;
    res << "ADTS packet (payload size: " << getPayloadSize() << ")" << std::endl;
    int syncWord = (((int)data[0] << 4) | ((data[1] >> 4) & 0x0F));
    if (syncWord != 0xfff){
      res << "  Sync word " << std::hex << syncWord << " != fff!" << std::endl;
    }
    if ((data[1] & 0x8) == 0x8){
      res << "  MPEG-2" << std::endl;
    }else{
      res << "  MPEG-4" << std::endl;
    }
    if ((data[1] & 0x6) != 0){res << "  Non-zero layer!" << std::endl;}
    if ((data[1] & 0x1) == 0x0){res << "  CRC present" << std::endl;}
    res << "  MPEG-4 audio object type: " << getAACProfile() << std::endl;
    res << "  Frequency: " << getFrequency() << "Hz" << std::endl;
    res << "  Channels: " << getChannelCount() << std::endl;
    res << "  Samples: " << getSampleCount() << std::endl;

    return res.str();
  }
  // Returns Init info used to init DTSC audio track
  std::string adts::getInit() const{
    std::string init;
    init.resize(2);

    init[0] = ((getAACProfile() & 0x1F) << 3) |
              ((getFrequencyIndex() & 0x0E) >> 1);
    init[1] = ((getFrequencyIndex() & 0x01) << 7) |
              ((getChannelConfig() & 0x0F) << 3); 
    
    return init;
  }
  adts::operator bool() const{
    return hasSync() && len && len >= getHeaderSize() && getFrequency() && getChannelCount() &&
           getSampleCount();
  }
  bool adts::hasSync() const{
    return len && (((int)data[0] << 4) | ((data[1] >> 4) & 0x0F)) == 0xfff;
  }

  uint32_t AudSpecConf::rate(const std::string & conf) {
    Utils::bitstream bs;
    bs.append(conf.data(), conf.size());
    if (bs.get(5) == 31) { bs.skip(6); }
    switch (bs.get(4)) {
      case 0: return 96000;
      case 1: return 88200;
      case 2: return 64000;
      case 3: return 48000;
      case 4: return 44100;
      case 5: return 32000;
      case 6: return 24000;
      case 7: return 22050;
      case 8: return 16000;
      case 9: return 12000;
      case 10: return 11025;
      case 11: return 8000;
      case 12: return 7350;
      case 15: return bs.get(24);
      default: return 0;
    }
  }

  // Channel configuration parsing implemented following ISO/IEC 14496-3:2019
  uint16_t AudSpecConf::channels(const std::string & conf) {
    Utils::bitstream bs;
    bs.append(conf.data(), conf.size());

    // Read the object type and frequency index
    uint8_t ot = bs.get(5);
    if (ot == 31) { ot = bs.get(6) + 32; }
    if (bs.get(4) == 15) { bs.skip(24); }
    uint8_t chanConfig = bs.get(4);

    // When channel config is set to zero the config is defined in the AOT specific config
    if (chanConfig == 0) {

      // Both SBR and parametric stereo may carry an underlying config
      if (ot == 5 || ot == 29) {
        if (bs.get(4) == 15) { bs.skip(24); }
        ot = bs.get(5);
        if (ot == 31) { ot = bs.get(6) + 32; }
      }

      // For AAC object type with a missing config we assume stereo
      if (!((ot >= 1 && ot <= 4) || ot == 6 || ot == 7 || ot == 17 || (ot >= 19 && ot <= 23))) {
        WARN_MSG("Assuming stereo for AAC object type %" PRIu8 " without channel configuration", ot);
        return 2;
      }

      bs.skip(1); // frameLengthFlag
      if (bs.get(1)) { bs.skip(14); } // if (dependsOnCoreCoder) coreCoderDelay
      bs.skip(11); // extensionFlag, PCE element_instance_tag, object_type, sampling_frequency_index
      uint8_t elements = bs.get(4) + bs.get(4) + bs.get(4); // front, side and back channel elements
      uint16_t chans = bs.get(2); // LFE channel elements
      bs.skip(7); // num_assoc_data_elements, num_valid_cc_elements
      if (bs.get(1)) { bs.skip(4); } // mono_mixdown_element_number
      if (bs.get(1)) { bs.skip(4); } // stereo_mixdown_element_number
      if (bs.get(1)) { bs.skip(3); } // matrix_mixdown_idx, pseudo_surround_enable
      if (bs.size() < elements * 5u) {
        WARN_MSG("Truncated AAC program config element; assuming stereo");
        return 2;
      }
      // for each element: is_cpe (1 bit) + tag_select (4 bits)
      for (uint8_t i = 0; i < elements; ++i) { chans += 1 + (bs.get(5) >> 4); }
      return chans ? chans : 2;
    }

    // Reserved bytes in current version of the ISO spec
    if (chanConfig > 7) {
      WARN_MSG("Unimplemented AAC channel configuration %" PRIu8, chanConfig);
      return 8;
    }

    // Channel config (non-zero) denotes the number of channels, except for 7 which denotes 8 channels
    if (chanConfig == 7) { return 8; }
    return chanConfig;
  }

  uint8_t AudSpecConf::objtype(const std::string & conf) {
    Utils::bitstream bs;
    bs.append(conf.data(), conf.size());
    uint8_t ot = bs.get(5);
    if (ot == 31) { return bs.get(6) + 32; }
    return ot;
  }

  uint16_t AudSpecConf::samples(const std::string & conf) {
    Utils::bitstream bs;
    bs.append(conf.data(), conf.size());
    if (bs.get(5) == 31) { bs.skip(6); } // skip object type
    if (bs.get(4) == 15) { bs.skip(24); } // frequency index
    bs.skip(4); // channel configuration
    if (bs.get(1)) return 960;
    return 1024;
  }
}// namespace aac
