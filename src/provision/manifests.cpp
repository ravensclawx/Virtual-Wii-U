#include "provision/manifests.h"
#include <algorithm>
#include <cctype>

namespace provision {

namespace {

constexpr uint8_t kUSA = 1u << 0;
constexpr uint8_t kEUR = 1u << 1;
constexpr uint8_t kJPN = 1u << 2;
constexpr uint8_t kAll = kUSA | kEUR | kJPN;

struct ReleaseInfo {
    const char* id;
    const char* date;
    uint8_t regionMask;
};

constexpr ReleaseInfo kReleases[] = {
    { "1.0.x", "Sep 2012 — Factory", kAll }, // 0
    { "2.0.0", "Nov 2012", kUSA | kEUR }, // 1
    { "2.1.0", "Dec 2012", kAll }, // 2
    { "2.1.3", "Mar 2013", kAll }, // 3
    { "3.0.0", "Apr 2013", kAll }, // 4
    { "3.0.1", "May 2013", kAll }, // 5
    { "3.1.0", "Jul 2013", kAll }, // 6
    { "4.0.0", "Sep 2013", kAll }, // 7
    { "4.0.1", "Oct 2013", kJPN }, // 8
    { "4.0.2", "Nov 2013", kAll }, // 9
    { "4.0.3", "Feb 2014", kAll }, // 10
    { "4.1.0", "Mar 2014", kAll }, // 11
    { "5.0.0", "Jun 2014", kAll }, // 12
    { "5.1.0", "Jul 2014", kAll }, // 13
    { "5.1.1", "Aug 2014", kAll }, // 14
    { "5.1.2", "Aug 2014", kAll }, // 15
    { "5.2.0", "Sep 2014", kAll }, // 16
    { "5.3.0", "Nov 2014", kAll }, // 17
    { "5.3.1", "Dec 2014", kAll }, // 18
    { "5.3.2", "Dec 2014", kAll }, // 19
    { "5.4.0", "Jun 2015", kAll }, // 20
    { "5.5.0", "Aug 2015", kAll }, // 21
    { "5.5.1", "Jan 2016", kAll }, // 22
    { "5.5.2", "Jul 2017", kAll }, // 23
    { "5.5.3", "Sep 2018", kAll }, // 24
    { "5.5.4", "Jun 2019", kEUR }, // 25
    { "5.5.5", "Mar 2021", kAll }, // 26
    { "5.5.6", "Aug 2022", kUSA }, // 27
};

struct VerStep { uint8_t rel; uint16_t ver; };

struct TitleHistory {
    uint64_t tid;
    bool slc;
    bool optional;
    const char* name;
    const VerStep* steps;
    uint8_t count;
};

constexpr VerStep kBoot1Steps[] = { {0,8296}, {1,8325}, {4,8339}, {6,8342}, {7,8354}, {12,8377} };

// ---- USA title version histories ----
constexpr VerStep kUSA_0[] = { {1,3733}, {2,3816}, {3,3955}, {4,4877}, {5,4914}, {6,5062}, {7,5632}, {9,5718}, {11,5883}, {12,8208}, {13,8776}, {14,8820}, {15,9602}, {16,9816}, {17,11336}, {19,11464}, {21,15702}, {26,15848} };
constexpr VerStep kUSA_1[] = { {0,1006}, {1,1006} };
constexpr VerStep kUSA_2[] = { {16,12} };
constexpr VerStep kUSA_3[] = { {0,0}, {1,0}, {7,1} };
constexpr VerStep kUSA_4[] = { {0,1054}, {1,1054}, {2,1057}, {3,1086}, {4,1104}, {5,1110}, {7,1132}, {12,2092}, {16,2108} };
constexpr VerStep kUSA_5[] = { {0,5127}, {1,5382}, {4,5406}, {7,5896}, {12,6164}, {16,6412} };
constexpr VerStep kUSA_6[] = { {0,5126}, {1,5382}, {4,5406}, {7,5896}, {12,6164}, {16,6412} };
constexpr VerStep kUSA_7[] = { {0,4864}, {1,4864}, {7,5120}, {12,5636}, {16,5890} };
constexpr VerStep kUSA_8[] = { {0,0}, {1,24}, {2,35}, {4,71}, {6,84}, {7,121}, {12,153}, {16,171}, {17,177}, {20,196}, {21,213}, {27,277} };
constexpr VerStep kUSA_9[] = { {0,0}, {1,96}, {2,144}, {3,178}, {4,192}, {5,195}, {6,208}, {7,288}, {9,320}, {10,336}, {11,352}, {12,368}, {13,384}, {14,400}, {15,432}, {16,448}, {17,464}, {18,480}, {19,496}, {20,512}, {21,528}, {22,544}, {23,560}, {24,576}, {26,608}, {27,624} };
constexpr VerStep kUSA_10[] = { {0,0}, {1,22}, {4,48}, {7,65}, {12,83}, {16,97} };
constexpr VerStep kUSA_11[] = { {0,0}, {1,24}, {2,35}, {4,72}, {6,84}, {7,120}, {12,137}, {16,153}, {17,164}, {20,178}, {21,197} };
constexpr VerStep kUSA_12[] = { {0,0}, {1,24}, {2,35}, {4,70}, {7,101}, {12,120}, {16,137} };
constexpr VerStep kUSA_13[] = { {0,0}, {1,24}, {2,35}, {4,69}, {7,103}, {27,131} };
constexpr VerStep kUSA_14[] = { {0,0}, {1,22}, {4,50} };
constexpr VerStep kUSA_15[] = { {1,6}, {4,36}, {7,49}, {13,65} };
constexpr VerStep kUSA_16[] = { {0,0}, {1,24}, {4,53} };
constexpr VerStep kUSA_17[] = { {0,0}, {1,24}, {4,53}, {7,85} };
constexpr VerStep kUSA_18[] = { {0,0}, {1,25}, {2,37}, {4,64}, {7,99}, {12,113}, {16,129} };
constexpr VerStep kUSA_19[] = { {1,9}, {2,19}, {7,55} };
constexpr VerStep kUSA_20[] = { {13,18}, {17,42} };
constexpr VerStep kUSA_21[] = { {12,14}, {13,16}, {16,20} };
constexpr VerStep kUSA_22[] = { {0,0}, {1,0}, {4,16}, {7,17}, {12,34} };
constexpr VerStep kUSA_23[] = { {0,0}, {1,0} };
constexpr VerStep kUSA_24[] = { {0,0}, {1,16}, {4,35}, {6,36}, {7,37}, {12,48} };
constexpr VerStep kUSA_25[] = { {0,0}, {1,0}, {2,17}, {4,32}, {16,66}, {24,80} };
constexpr VerStep kUSA_26[] = { {0,0}, {1,17}, {2,18}, {4,36}, {7,51}, {11,55}, {12,68}, {13,71}, {16,84}, {17,100}, {20,104}, {21,116}, {23,128} };
constexpr VerStep kUSA_27[] = { {0,0}, {1,16}, {4,32}, {12,48}, {21,64} };
constexpr VerStep kUSA_28[] = { {0,0}, {1,0}, {4,16}, {17,32}, {21,48} };
constexpr VerStep kUSA_29[] = { {0,0}, {1,5}, {4,16}, {7,17}, {12,20}, {24,32} };
constexpr VerStep kUSA_30[] = { {0,1}, {1,1} };
constexpr VerStep kUSA_31[] = { {0,0}, {1,0} };
constexpr VerStep kUSA_32[] = { {0,0}, {1,21}, {2,25}, {4,36}, {6,39}, {7,43}, {12,46}, {13,49}, {16,51} };
constexpr VerStep kUSA_33[] = { {0,0}, {1,18}, {2,19}, {4,33}, {6,49}, {7,68}, {11,80}, {12,100}, {13,115}, {16,133}, {20,147}, {21,162} };
constexpr VerStep kUSA_34[] = { {0,0}, {1,0}, {4,16} };
constexpr VerStep kUSA_35[] = { {0,0}, {1,0}, {4,16} };
constexpr VerStep kUSA_36[] = { {7,18}, {12,21}, {13,48} };
constexpr VerStep kUSA_37[] = { {11,1} };
constexpr VerStep kUSA_38[] = { {12,3}, {16,16}, {21,18} };
constexpr VerStep kUSA_39[] = { {12,2}, {16,4}, {20,6}, {21,8} };
constexpr VerStep kUSA_40[] = { {12,0} };
constexpr VerStep kUSA_41[] = { {13,0} };
constexpr VerStep kUSA_42[] = { {0,0}, {1,0} };
constexpr VerStep kUSA_43[] = { {1,24}, {2,35}, {4,72}, {6,84}, {7,117}, {11,129}, {12,153}, {16,169}, {20,180}, {21,197} };
constexpr VerStep kUSA_44[] = { {0,0}, {1,0} };
constexpr VerStep kUSA_45[] = { {1,16}, {4,18}, {7,70}, {12,80}, {16,100} };
constexpr VerStep kUSA_46[] = { {0,0}, {1,0}, {4,16}, {12,71} };
constexpr VerStep kUSA_47[] = { {1,8}, {2,20}, {4,49}, {7,89}, {11,102}, {12,113}, {14,130}, {17,177}, {18,193}, {20,220}, {21,231}, {22,241}, {23,258} };
constexpr VerStep kUSA_48[] = { {1,8}, {2,19}, {4,72}, {13,81} };
constexpr VerStep kUSA_49[] = { {1,10}, {2,20}, {4,52}, {7,90}, {13,100}, {16,114}, {17,131} };
constexpr VerStep kUSA_50[] = { {1,8}, {2,19}, {4,54}, {7,85}, {12,105}, {16,121} };
constexpr VerStep kUSA_51[] = { {1,9}, {2,18}, {4,52}, {7,90}, {12,107}, {13,113} };
constexpr VerStep kUSA_52[] = { {0,0}, {1,16} };
constexpr VerStep kUSA_53[] = { {1,23}, {2,34}, {4,68} };
constexpr VerStep kUSA_54[] = { {1,6}, {2,21}, {4,50}, {7,83}, {12,96} };
constexpr VerStep kUSA_55[] = { {1,9}, {2,18}, {4,48}, {6,68}, {11,91}, {12,102}, {16,117}, {17,130}, {18,145} };
constexpr VerStep kUSA_56[] = { {13,9}, {17,16}, {20,34}, {21,49}, {23,66} };
constexpr VerStep kUSA_57[] = { {16,0}, {17,24} };
constexpr TitleHistory kTitlesUSA[] = {
    { 0x0005001010000100ull, true , false, "boot1 (Second-Stage Bootloader)", kBoot1Steps, sizeof(kBoot1Steps)/sizeof(VerStep) },
    { 0x000500101000400Aull, true , false, "OSv10 (IOSU + Cafe OS)", kUSA_0, sizeof(kUSA_0)/sizeof(VerStep) },
    { 0x0005001010004009ull, true , true , "OSv9 (Launch / Compat OS)", kUSA_1, sizeof(kUSA_1)/sizeof(VerStep) },
    { 0x0005001010004001ull, true , true , "OSv1 (Safe Mode OS)", kUSA_2, sizeof(kUSA_2)/sizeof(VerStep) },
    { 0x0005001010004000ull, true , true , "OSv0 (vWii Compat OS)", kUSA_3, sizeof(kUSA_3)/sizeof(VerStep) },
    { 0x00050010100040FFull, true , true , "OSv255 (Recovery OS)", kUSA_4, sizeof(kUSA_4)/sizeof(VerStep) },
    { 0x0005001010000200ull, false, false, "DRH Wireless Firmware", kUSA_5, sizeof(kUSA_5)/sizeof(VerStep) },
    { 0x0005001010043100ull, false, false, "GamePad Firmware", kUSA_6, sizeof(kUSA_6)/sizeof(VerStep) },
    { 0x0005001010044100ull, false, true , "GamePad Language Data", kUSA_7, sizeof(kUSA_7)/sizeof(VerStep) },
    { 0x0005001010040100ull, false, false, "Wii U Menu", kUSA_8, sizeof(kUSA_8)/sizeof(VerStep) },
    { 0x0005001010041100ull, false, false, "System Version Data", kUSA_9, sizeof(kUSA_9)/sizeof(VerStep) },
    { 0x0005001010045100ull, false, true , "System Updater", kUSA_10, sizeof(kUSA_10)/sizeof(VerStep) },
    { 0x0005001010047100ull, false, false, "System Settings", kUSA_11, sizeof(kUSA_11)/sizeof(VerStep) },
    { 0x0005001010048100ull, false, true , "Parental Controls", kUSA_12, sizeof(kUSA_12)/sizeof(VerStep) },
    { 0x0005001010049100ull, false, false, "User Settings", kUSA_13, sizeof(kUSA_13)/sizeof(VerStep) },
    { 0x000500101004A100ull, false, false, "Mii Maker", kUSA_14, sizeof(kUSA_14)/sizeof(VerStep) },
    { 0x000500101004B100ull, false, false, "Account Settings", kUSA_15, sizeof(kUSA_15)/sizeof(VerStep) },
    { 0x000500101004C100ull, false, true , "Daily Log", kUSA_16, sizeof(kUSA_16)/sizeof(VerStep) },
    { 0x000500101004D100ull, false, true , "Notifications", kUSA_17, sizeof(kUSA_17)/sizeof(VerStep) },
    { 0x000500101004E100ull, false, true , "Health & Safety", kUSA_18, sizeof(kUSA_18)/sizeof(VerStep) },
    { 0x000500101005A100ull, false, true , "Wii U Chat", kUSA_19, sizeof(kUSA_19)/sizeof(VerStep) },
    { 0x0005001010062100ull, false, true , "System Transfer", kUSA_20, sizeof(kUSA_20)/sizeof(VerStep) },
    { 0x0005001010066000ull, false, false, "ECO Process", kUSA_21, sizeof(kUSA_21)/sizeof(VerStep) },
    { 0x0005001B10042300ull, false, false, "System Exceptions", kUSA_22, sizeof(kUSA_22)/sizeof(VerStep) },
    { 0x0005001B10042400ull, false, false, "Shared System Fonts", kUSA_23, sizeof(kUSA_23)/sizeof(VerStep) },
    { 0x0005001B1004F000ull, false, false, "Software Keyboard Data", kUSA_24, sizeof(kUSA_24)/sizeof(VerStep) },
    { 0x0005001B10050000ull, false, false, "Device EULA", kUSA_25, sizeof(kUSA_25)/sizeof(VerStep) },
    { 0x0005001B10051000ull, false, false, "Error EULA Data", kUSA_26, sizeof(kUSA_26)/sizeof(VerStep) },
    { 0x0005001B10052000ull, false, false, "Country & Region Data", kUSA_27, sizeof(kUSA_27)/sizeof(VerStep) },
    { 0x0005001B10053000ull, false, true , "Browser Filter Data", kUSA_28, sizeof(kUSA_28)/sizeof(VerStep) },
    { 0x0005001B10054000ull, false, false, "SSL Root Certificates", kUSA_29, sizeof(kUSA_29)/sizeof(VerStep) },
    { 0x0005001B10056000ull, false, false, "Mii Resources (FFL)", kUSA_30, sizeof(kUSA_30)/sizeof(VerStep) },
    { 0x0005001B10057000ull, false, false, "System Sounds & Splash", kUSA_31, sizeof(kUSA_31)/sizeof(VerStep) },
    { 0x0005001B10058000ull, false, false, "DRM Resources", kUSA_32, sizeof(kUSA_32)/sizeof(VerStep) },
    { 0x0005001B10059100ull, false, true , "Electronic Manual Data", kUSA_33, sizeof(kUSA_33)/sizeof(VerStep) },
    { 0x0005001B1005C000ull, false, false, "eShop Country Data", kUSA_34, sizeof(kUSA_34)/sizeof(VerStep) },
    { 0x0005001B1005F000ull, false, false, "System Config Manifests", kUSA_35, sizeof(kUSA_35)/sizeof(VerStep) },
    { 0x0005001B10063000ull, false, true , "Migration Data", kUSA_36, sizeof(kUSA_36)/sizeof(VerStep) },
    { 0x0005001B10065000ull, false, true , "Telemetry Config", kUSA_37, sizeof(kUSA_37)/sizeof(VerStep) },
    { 0x0005001B10067100ull, false, true , "Environment Tokens", kUSA_38, sizeof(kUSA_38)/sizeof(VerStep) },
    { 0x0005001B10068000ull, false, false, "MCP Title Index", kUSA_39, sizeof(kUSA_39)/sizeof(VerStep) },
    { 0x0005001B10069100ull, false, true , "Quick Start Resources", kUSA_40, sizeof(kUSA_40)/sizeof(VerStep) },
    { 0x0005001B1006C000ull, false, true , "System Data 6C00", kUSA_41, sizeof(kUSA_41)/sizeof(VerStep) },
    { 0x0005003010010109ull, false, false, "HOME Menu Applet (OSv9)", kUSA_42, sizeof(kUSA_42)/sizeof(VerStep) },
    { 0x000500301001010Aull, false, false, "HOME Menu Applet", kUSA_43, sizeof(kUSA_43)/sizeof(VerStep) },
    { 0x0005003010011109ull, false, false, "Error Display Applet (OSv9)", kUSA_44, sizeof(kUSA_44)/sizeof(VerStep) },
    { 0x000500301001110Aull, false, false, "Error Display Applet", kUSA_45, sizeof(kUSA_45)/sizeof(VerStep) },
    { 0x00050030100111FFull, false, true , "Error Display Applet (OSv255)", kUSA_46, sizeof(kUSA_46)/sizeof(VerStep) },
    { 0x000500301001210Aull, false, false, "Internet Browser Applet", kUSA_47, sizeof(kUSA_47)/sizeof(VerStep) },
    { 0x000500301001310Aull, false, true , "Electronic Manual Applet", kUSA_48, sizeof(kUSA_48)/sizeof(VerStep) },
    { 0x000500301001410Aull, false, true , "eShop Applet", kUSA_49, sizeof(kUSA_49)/sizeof(VerStep) },
    { 0x000500301001510Aull, false, true , "Friend List Applet", kUSA_50, sizeof(kUSA_50)/sizeof(VerStep) },
    { 0x000500301001610Aull, false, true , "TVii Applet", kUSA_51, sizeof(kUSA_51)/sizeof(VerStep) },
    { 0x0005003010017109ull, false, true , "Overlay Applet (OSv9)", kUSA_52, sizeof(kUSA_52)/sizeof(VerStep) },
    { 0x000500301001710Aull, false, true , "Overlay Applet", kUSA_53, sizeof(kUSA_53)/sizeof(VerStep) },
    { 0x000500301001810Aull, false, true , "Download Management Applet", kUSA_54, sizeof(kUSA_54)/sizeof(VerStep) },
    { 0x000500301001910Aull, false, true , "Miiverse Applet", kUSA_55, sizeof(kUSA_55)/sizeof(VerStep) },
    { 0x000500301001A10Aull, false, true , "AOC Overlay Applet", kUSA_56, sizeof(kUSA_56)/sizeof(VerStep) },
    { 0x000500301006D10Aull, false, true , "amiibo Settings Applet", kUSA_57, sizeof(kUSA_57)/sizeof(VerStep) },
};

// ---- EUR title version histories ----
constexpr VerStep kEUR_0[] = { {1,3733}, {2,3816}, {3,3955}, {4,4877}, {5,4914}, {6,5062}, {7,5632}, {9,5718}, {11,5883}, {12,8208}, {13,8776}, {14,8820}, {15,9602}, {16,9816}, {17,11336}, {19,11464}, {21,15702}, {26,15848} };
constexpr VerStep kEUR_1[] = { {0,1006}, {1,1006} };
constexpr VerStep kEUR_2[] = { {16,12} };
constexpr VerStep kEUR_3[] = { {0,0}, {1,0}, {7,1} };
constexpr VerStep kEUR_4[] = { {0,1054}, {1,1054}, {2,1057}, {3,1086}, {4,1104}, {5,1110}, {7,1132}, {12,2092}, {16,2108} };
constexpr VerStep kEUR_5[] = { {0,5127}, {1,5382}, {4,5406}, {7,5896}, {12,6164}, {16,6412} };
constexpr VerStep kEUR_6[] = { {0,5126}, {1,5382}, {4,5406}, {7,5896}, {12,6164}, {16,6412} };
constexpr VerStep kEUR_7[] = { {0,4864}, {1,4864}, {7,5120}, {12,5636}, {16,5890} };
constexpr VerStep kEUR_8[] = { {0,0}, {1,24}, {2,35}, {4,71}, {6,84}, {7,121}, {12,153}, {16,171}, {17,177}, {20,196}, {24,241}, {25,257} };
constexpr VerStep kEUR_9[] = { {0,0}, {1,17}, {1,96}, {2,144}, {3,178}, {4,192}, {5,195}, {6,208}, {7,288}, {9,320}, {10,336}, {11,352}, {12,368}, {13,384}, {14,400}, {15,432}, {16,448}, {17,464}, {18,480}, {19,496}, {20,512}, {21,528}, {22,544}, {23,560}, {24,576}, {25,592}, {26,608} };
constexpr VerStep kEUR_10[] = { {0,0}, {1,22}, {4,48}, {7,66}, {12,83}, {16,97} };
constexpr VerStep kEUR_11[] = { {0,0}, {1,24}, {2,35}, {4,72}, {6,84}, {7,120}, {12,137}, {16,153}, {17,164}, {20,178}, {24,209} };
constexpr VerStep kEUR_12[] = { {0,0}, {1,24}, {2,35}, {4,70}, {7,101}, {12,120}, {16,137} };
constexpr VerStep kEUR_13[] = { {0,0}, {1,24}, {2,35}, {4,69}, {7,103}, {24,113} };
constexpr VerStep kEUR_14[] = { {0,0}, {1,22}, {4,50} };
constexpr VerStep kEUR_15[] = { {1,6}, {4,36}, {7,49}, {13,65} };
constexpr VerStep kEUR_16[] = { {0,0}, {1,24}, {4,53} };
constexpr VerStep kEUR_17[] = { {0,0}, {1,24}, {4,53}, {7,85} };
constexpr VerStep kEUR_18[] = { {0,0}, {1,25}, {2,34}, {4,64}, {7,99}, {12,113}, {13,129} };
constexpr VerStep kEUR_19[] = { {1,9}, {2,19}, {7,55} };
constexpr VerStep kEUR_20[] = { {13,18}, {17,42} };
constexpr VerStep kEUR_21[] = { {12,14}, {13,16}, {16,20} };
constexpr VerStep kEUR_22[] = { {0,0}, {1,0}, {4,16}, {7,17}, {12,34} };
constexpr VerStep kEUR_23[] = { {0,0}, {1,0} };
constexpr VerStep kEUR_24[] = { {0,0}, {1,16}, {4,35}, {6,36}, {7,37}, {12,48} };
constexpr VerStep kEUR_25[] = { {0,0}, {1,0}, {2,17}, {4,32}, {16,66}, {24,80} };
constexpr VerStep kEUR_26[] = { {0,0}, {1,17}, {2,18}, {4,36}, {7,51}, {11,55}, {12,68}, {13,71}, {16,84}, {17,100}, {20,104}, {21,116}, {23,128} };
constexpr VerStep kEUR_27[] = { {0,0}, {1,16}, {4,32}, {12,48}, {21,64} };
constexpr VerStep kEUR_28[] = { {0,0}, {1,0}, {4,16}, {17,32}, {21,48} };
constexpr VerStep kEUR_29[] = { {0,0}, {1,5}, {4,16}, {7,17}, {12,20}, {24,32} };
constexpr VerStep kEUR_30[] = { {0,1}, {1,1} };
constexpr VerStep kEUR_31[] = { {0,0}, {1,0} };
constexpr VerStep kEUR_32[] = { {0,0}, {1,21}, {2,25}, {4,36}, {6,39}, {7,43}, {12,46}, {13,49}, {16,51} };
constexpr VerStep kEUR_33[] = { {0,0}, {1,18}, {2,19}, {4,35}, {6,48}, {7,68}, {11,80}, {12,100}, {13,115}, {16,133}, {20,147}, {21,162} };
constexpr VerStep kEUR_34[] = { {0,0}, {1,0}, {4,16} };
constexpr VerStep kEUR_35[] = { {0,0}, {1,0}, {4,16} };
constexpr VerStep kEUR_36[] = { {7,18}, {12,21}, {13,48} };
constexpr VerStep kEUR_37[] = { {11,1} };
constexpr VerStep kEUR_38[] = { {12,3}, {16,16} };
constexpr VerStep kEUR_39[] = { {12,2}, {16,4}, {20,6}, {21,8} };
constexpr VerStep kEUR_40[] = { {12,0} };
constexpr VerStep kEUR_41[] = { {13,0} };
constexpr VerStep kEUR_42[] = { {0,0}, {1,0} };
constexpr VerStep kEUR_43[] = { {1,24}, {2,35}, {4,72}, {6,84}, {7,117}, {11,129}, {12,153}, {16,169}, {20,180} };
constexpr VerStep kEUR_44[] = { {0,0}, {1,0} };
constexpr VerStep kEUR_45[] = { {1,16}, {4,18}, {7,70}, {12,80}, {16,100} };
constexpr VerStep kEUR_46[] = { {0,0}, {1,0}, {4,16}, {12,71} };
constexpr VerStep kEUR_47[] = { {1,8}, {2,20}, {4,49}, {7,89}, {11,102}, {12,113}, {14,130}, {17,177}, {18,193}, {20,220}, {21,231}, {22,241}, {23,258} };
constexpr VerStep kEUR_48[] = { {1,8}, {2,19}, {4,72}, {13,81} };
constexpr VerStep kEUR_49[] = { {1,10}, {2,20}, {4,52}, {7,90}, {13,100}, {16,114}, {17,131} };
constexpr VerStep kEUR_50[] = { {1,8}, {2,19}, {4,54}, {7,85}, {12,105}, {16,121} };
constexpr VerStep kEUR_51[] = { {1,9}, {2,18}, {4,52}, {7,90}, {12,107}, {13,113} };
constexpr VerStep kEUR_52[] = { {0,0}, {1,16} };
constexpr VerStep kEUR_53[] = { {1,23}, {2,34}, {4,68} };
constexpr VerStep kEUR_54[] = { {1,6}, {2,21}, {4,50}, {7,83}, {12,96} };
constexpr VerStep kEUR_55[] = { {1,9}, {2,18}, {4,48}, {6,68}, {11,91}, {12,102}, {16,117}, {17,130}, {18,145} };
constexpr VerStep kEUR_56[] = { {13,9}, {17,16}, {20,34}, {21,49}, {23,66} };
constexpr VerStep kEUR_57[] = { {16,0}, {17,24} };
constexpr TitleHistory kTitlesEUR[] = {
    { 0x0005001010000100ull, true , false, "boot1 (Second-Stage Bootloader)", kBoot1Steps, sizeof(kBoot1Steps)/sizeof(VerStep) },
    { 0x000500101000400Aull, true , false, "OSv10 (IOSU + Cafe OS)", kEUR_0, sizeof(kEUR_0)/sizeof(VerStep) },
    { 0x0005001010004009ull, true , true , "OSv9 (Launch / Compat OS)", kEUR_1, sizeof(kEUR_1)/sizeof(VerStep) },
    { 0x0005001010004001ull, true , true , "OSv1 (Safe Mode OS)", kEUR_2, sizeof(kEUR_2)/sizeof(VerStep) },
    { 0x0005001010004000ull, true , true , "OSv0 (vWii Compat OS)", kEUR_3, sizeof(kEUR_3)/sizeof(VerStep) },
    { 0x00050010100040FFull, true , true , "OSv255 (Recovery OS)", kEUR_4, sizeof(kEUR_4)/sizeof(VerStep) },
    { 0x0005001010000200ull, false, false, "DRH Wireless Firmware", kEUR_5, sizeof(kEUR_5)/sizeof(VerStep) },
    { 0x0005001010043200ull, false, false, "GamePad Firmware", kEUR_6, sizeof(kEUR_6)/sizeof(VerStep) },
    { 0x0005001010044200ull, false, true , "GamePad Language Data", kEUR_7, sizeof(kEUR_7)/sizeof(VerStep) },
    { 0x0005001010040200ull, false, false, "Wii U Menu", kEUR_8, sizeof(kEUR_8)/sizeof(VerStep) },
    { 0x0005001010041200ull, false, false, "System Version Data", kEUR_9, sizeof(kEUR_9)/sizeof(VerStep) },
    { 0x0005001010045200ull, false, true , "System Updater", kEUR_10, sizeof(kEUR_10)/sizeof(VerStep) },
    { 0x0005001010047200ull, false, false, "System Settings", kEUR_11, sizeof(kEUR_11)/sizeof(VerStep) },
    { 0x0005001010048200ull, false, true , "Parental Controls", kEUR_12, sizeof(kEUR_12)/sizeof(VerStep) },
    { 0x0005001010049200ull, false, false, "User Settings", kEUR_13, sizeof(kEUR_13)/sizeof(VerStep) },
    { 0x000500101004A200ull, false, false, "Mii Maker", kEUR_14, sizeof(kEUR_14)/sizeof(VerStep) },
    { 0x000500101004B200ull, false, false, "Account Settings", kEUR_15, sizeof(kEUR_15)/sizeof(VerStep) },
    { 0x000500101004C200ull, false, true , "Daily Log", kEUR_16, sizeof(kEUR_16)/sizeof(VerStep) },
    { 0x000500101004D200ull, false, true , "Notifications", kEUR_17, sizeof(kEUR_17)/sizeof(VerStep) },
    { 0x000500101004E200ull, false, true , "Health & Safety", kEUR_18, sizeof(kEUR_18)/sizeof(VerStep) },
    { 0x000500101005A200ull, false, true , "Wii U Chat", kEUR_19, sizeof(kEUR_19)/sizeof(VerStep) },
    { 0x0005001010062200ull, false, true , "System Transfer", kEUR_20, sizeof(kEUR_20)/sizeof(VerStep) },
    { 0x0005001010066000ull, false, false, "ECO Process", kEUR_21, sizeof(kEUR_21)/sizeof(VerStep) },
    { 0x0005001B10042300ull, false, false, "System Exceptions", kEUR_22, sizeof(kEUR_22)/sizeof(VerStep) },
    { 0x0005001B10042400ull, false, false, "Shared System Fonts", kEUR_23, sizeof(kEUR_23)/sizeof(VerStep) },
    { 0x0005001B1004F000ull, false, false, "Software Keyboard Data", kEUR_24, sizeof(kEUR_24)/sizeof(VerStep) },
    { 0x0005001B10050000ull, false, false, "Device EULA", kEUR_25, sizeof(kEUR_25)/sizeof(VerStep) },
    { 0x0005001B10051000ull, false, false, "Error EULA Data", kEUR_26, sizeof(kEUR_26)/sizeof(VerStep) },
    { 0x0005001B10052000ull, false, false, "Country & Region Data", kEUR_27, sizeof(kEUR_27)/sizeof(VerStep) },
    { 0x0005001B10053000ull, false, true , "Browser Filter Data", kEUR_28, sizeof(kEUR_28)/sizeof(VerStep) },
    { 0x0005001B10054000ull, false, false, "SSL Root Certificates", kEUR_29, sizeof(kEUR_29)/sizeof(VerStep) },
    { 0x0005001B10056000ull, false, false, "Mii Resources (FFL)", kEUR_30, sizeof(kEUR_30)/sizeof(VerStep) },
    { 0x0005001B10057000ull, false, false, "System Sounds & Splash", kEUR_31, sizeof(kEUR_31)/sizeof(VerStep) },
    { 0x0005001B10058000ull, false, false, "DRM Resources", kEUR_32, sizeof(kEUR_32)/sizeof(VerStep) },
    { 0x0005001B10059200ull, false, true , "Electronic Manual Data", kEUR_33, sizeof(kEUR_33)/sizeof(VerStep) },
    { 0x0005001B1005C000ull, false, false, "eShop Country Data", kEUR_34, sizeof(kEUR_34)/sizeof(VerStep) },
    { 0x0005001B1005F000ull, false, false, "System Config Manifests", kEUR_35, sizeof(kEUR_35)/sizeof(VerStep) },
    { 0x0005001B10063000ull, false, true , "Migration Data", kEUR_36, sizeof(kEUR_36)/sizeof(VerStep) },
    { 0x0005001B10065000ull, false, true , "Telemetry Config", kEUR_37, sizeof(kEUR_37)/sizeof(VerStep) },
    { 0x0005001B10067200ull, false, true , "Environment Tokens", kEUR_38, sizeof(kEUR_38)/sizeof(VerStep) },
    { 0x0005001B10068000ull, false, false, "MCP Title Index", kEUR_39, sizeof(kEUR_39)/sizeof(VerStep) },
    { 0x0005001B10069200ull, false, true , "Quick Start Resources", kEUR_40, sizeof(kEUR_40)/sizeof(VerStep) },
    { 0x0005001B1006C000ull, false, true , "System Data 6C00", kEUR_41, sizeof(kEUR_41)/sizeof(VerStep) },
    { 0x0005003010010209ull, false, false, "HOME Menu Applet (OSv9)", kEUR_42, sizeof(kEUR_42)/sizeof(VerStep) },
    { 0x000500301001020Aull, false, false, "HOME Menu Applet", kEUR_43, sizeof(kEUR_43)/sizeof(VerStep) },
    { 0x0005003010011209ull, false, false, "Error Display Applet (OSv9)", kEUR_44, sizeof(kEUR_44)/sizeof(VerStep) },
    { 0x000500301001120Aull, false, false, "Error Display Applet", kEUR_45, sizeof(kEUR_45)/sizeof(VerStep) },
    { 0x00050030100112FFull, false, true , "Error Display Applet (OSv255)", kEUR_46, sizeof(kEUR_46)/sizeof(VerStep) },
    { 0x000500301001220Aull, false, false, "Internet Browser Applet", kEUR_47, sizeof(kEUR_47)/sizeof(VerStep) },
    { 0x000500301001320Aull, false, true , "Electronic Manual Applet", kEUR_48, sizeof(kEUR_48)/sizeof(VerStep) },
    { 0x000500301001420Aull, false, true , "eShop Applet", kEUR_49, sizeof(kEUR_49)/sizeof(VerStep) },
    { 0x000500301001520Aull, false, true , "Friend List Applet", kEUR_50, sizeof(kEUR_50)/sizeof(VerStep) },
    { 0x000500301001620Aull, false, true , "TVii Applet", kEUR_51, sizeof(kEUR_51)/sizeof(VerStep) },
    { 0x0005003010017209ull, false, true , "Overlay Applet (OSv9)", kEUR_52, sizeof(kEUR_52)/sizeof(VerStep) },
    { 0x000500301001720Aull, false, true , "Overlay Applet", kEUR_53, sizeof(kEUR_53)/sizeof(VerStep) },
    { 0x000500301001820Aull, false, true , "Download Management Applet", kEUR_54, sizeof(kEUR_54)/sizeof(VerStep) },
    { 0x000500301001920Aull, false, true , "Miiverse Applet", kEUR_55, sizeof(kEUR_55)/sizeof(VerStep) },
    { 0x000500301001A10Aull, false, true , "AOC Overlay Applet", kEUR_56, sizeof(kEUR_56)/sizeof(VerStep) },
    { 0x000500301006D20Aull, false, true , "amiibo Settings Applet", kEUR_57, sizeof(kEUR_57)/sizeof(VerStep) },
};

// ---- JPN title version histories ----
constexpr VerStep kJPN_0[] = { {2,3816}, {3,3955}, {4,4877}, {5,4914}, {6,5062}, {7,5632}, {9,5718}, {11,5883}, {12,8208}, {13,8776}, {14,8820}, {15,9602}, {16,9816}, {17,11336}, {19,11464}, {21,15702}, {26,15848} };
constexpr VerStep kJPN_1[] = { {0,1006}, {2,1006} };
constexpr VerStep kJPN_2[] = { {16,12} };
constexpr VerStep kJPN_3[] = { {0,0}, {2,0}, {7,1} };
constexpr VerStep kJPN_4[] = { {0,1054}, {2,1057}, {3,1086}, {4,1104}, {5,1110}, {7,1132}, {12,2092}, {16,2108} };
constexpr VerStep kJPN_5[] = { {0,5127}, {2,5382}, {4,5406}, {7,5896}, {12,6164}, {16,6412} };
constexpr VerStep kJPN_6[] = { {0,5126}, {2,5382}, {4,5406}, {7,5896}, {12,6164}, {16,6412} };
constexpr VerStep kJPN_7[] = { {0,4864}, {2,4864}, {7,5120}, {12,5636}, {16,5890} };
constexpr VerStep kJPN_8[] = { {0,0}, {2,35}, {4,71}, {6,84}, {7,121}, {8,128}, {12,153}, {16,171}, {17,177}, {20,196}, {21,212}, {23,226} };
constexpr VerStep kJPN_9[] = { {0,0}, {1,17}, {2,144}, {3,178}, {4,192}, {5,195}, {6,208}, {7,288}, {8,304}, {9,320}, {10,336}, {11,352}, {12,368}, {13,384}, {14,400}, {15,432}, {16,448}, {17,464}, {18,480}, {19,496}, {20,512}, {21,528}, {22,544}, {23,560}, {24,576}, {26,608} };
constexpr VerStep kJPN_10[] = { {0,0}, {2,22}, {4,48}, {7,65}, {12,83}, {16,97} };
constexpr VerStep kJPN_11[] = { {0,0}, {2,35}, {4,72}, {6,84}, {7,120}, {12,137}, {16,153}, {17,164}, {20,178} };
constexpr VerStep kJPN_12[] = { {0,0}, {2,35}, {4,70}, {7,101}, {12,120}, {16,137} };
constexpr VerStep kJPN_13[] = { {0,0}, {2,35}, {4,69}, {7,103} };
constexpr VerStep kJPN_14[] = { {0,0}, {2,22}, {4,50} };
constexpr VerStep kJPN_15[] = { {2,6}, {4,36}, {7,49}, {13,65} };
constexpr VerStep kJPN_16[] = { {0,0}, {2,24}, {4,53} };
constexpr VerStep kJPN_17[] = { {0,0}, {2,24}, {4,53}, {7,85} };
constexpr VerStep kJPN_18[] = { {0,0}, {2,36}, {4,64}, {7,99}, {12,113}, {13,129} };
constexpr VerStep kJPN_19[] = { {2,19}, {7,55} };
constexpr VerStep kJPN_20[] = { {13,18}, {17,40} };
constexpr VerStep kJPN_21[] = { {12,14}, {13,16}, {16,20} };
constexpr VerStep kJPN_22[] = { {0,0}, {2,0}, {4,16}, {7,17}, {12,34} };
constexpr VerStep kJPN_23[] = { {0,0}, {2,0} };
constexpr VerStep kJPN_24[] = { {0,0}, {2,16}, {4,35}, {6,36}, {7,37}, {12,48} };
constexpr VerStep kJPN_25[] = { {0,0}, {2,17}, {4,32}, {16,66}, {24,80} };
constexpr VerStep kJPN_26[] = { {0,0}, {2,18}, {4,36}, {7,51}, {11,55}, {12,68}, {13,71}, {16,84}, {17,100}, {20,104}, {21,116}, {23,128} };
constexpr VerStep kJPN_27[] = { {0,0}, {2,16}, {4,32}, {12,48}, {21,64} };
constexpr VerStep kJPN_28[] = { {0,0}, {2,0}, {4,16}, {17,32}, {21,48} };
constexpr VerStep kJPN_29[] = { {0,0}, {2,5}, {4,16}, {7,17}, {12,20}, {24,32} };
constexpr VerStep kJPN_30[] = { {0,1}, {2,1} };
constexpr VerStep kJPN_31[] = { {0,0}, {2,0} };
constexpr VerStep kJPN_32[] = { {0,0}, {2,25}, {4,36}, {6,39}, {7,43}, {12,46}, {13,49}, {16,51} };
constexpr VerStep kJPN_33[] = { {0,0}, {2,19}, {4,33}, {6,48}, {7,68}, {11,80}, {12,100}, {13,115}, {16,133}, {20,147}, {21,162} };
constexpr VerStep kJPN_34[] = { {0,0}, {2,0}, {4,16} };
constexpr VerStep kJPN_35[] = { {0,0}, {2,0}, {4,16} };
constexpr VerStep kJPN_36[] = { {7,18}, {12,21}, {13,48} };
constexpr VerStep kJPN_37[] = { {11,1} };
constexpr VerStep kJPN_38[] = { {12,3}, {16,16} };
constexpr VerStep kJPN_39[] = { {12,2}, {16,4}, {20,6}, {21,8} };
constexpr VerStep kJPN_40[] = { {12,0} };
constexpr VerStep kJPN_41[] = { {13,0} };
constexpr VerStep kJPN_42[] = { {0,0}, {2,0} };
constexpr VerStep kJPN_43[] = { {2,35}, {4,72}, {6,84}, {7,117}, {11,129}, {12,153}, {16,169}, {20,180} };
constexpr VerStep kJPN_44[] = { {0,0}, {2,0} };
constexpr VerStep kJPN_45[] = { {2,16}, {4,18}, {7,70}, {12,80}, {16,100} };
constexpr VerStep kJPN_46[] = { {0,0}, {2,0}, {4,16}, {12,71} };
constexpr VerStep kJPN_47[] = { {2,20}, {4,49}, {7,89}, {11,102}, {12,113}, {14,130}, {17,177}, {18,193}, {20,220}, {21,231}, {22,241}, {23,258} };
constexpr VerStep kJPN_48[] = { {2,19}, {4,72}, {13,81} };
constexpr VerStep kJPN_49[] = { {2,20}, {4,52}, {7,90}, {13,100}, {16,114}, {17,131} };
constexpr VerStep kJPN_50[] = { {2,19}, {4,54}, {7,85}, {12,105}, {16,121} };
constexpr VerStep kJPN_51[] = { {2,18}, {4,52}, {7,90}, {12,107}, {13,113} };
constexpr VerStep kJPN_52[] = { {0,0}, {2,16} };
constexpr VerStep kJPN_53[] = { {2,34}, {4,68} };
constexpr VerStep kJPN_54[] = { {2,21}, {4,50}, {7,83}, {12,96} };
constexpr VerStep kJPN_55[] = { {2,18}, {4,48}, {6,68}, {11,91}, {12,102}, {16,117}, {17,130}, {18,145} };
constexpr VerStep kJPN_56[] = { {13,9}, {17,16}, {20,34}, {21,49}, {23,66} };
constexpr VerStep kJPN_57[] = { {16,0}, {17,24} };
constexpr TitleHistory kTitlesJPN[] = {
    { 0x0005001010000100ull, true , false, "boot1 (Second-Stage Bootloader)", kBoot1Steps, sizeof(kBoot1Steps)/sizeof(VerStep) },
    { 0x000500101000400Aull, true , false, "OSv10 (IOSU + Cafe OS)", kJPN_0, sizeof(kJPN_0)/sizeof(VerStep) },
    { 0x0005001010004009ull, true , true , "OSv9 (Launch / Compat OS)", kJPN_1, sizeof(kJPN_1)/sizeof(VerStep) },
    { 0x0005001010004001ull, true , true , "OSv1 (Safe Mode OS)", kJPN_2, sizeof(kJPN_2)/sizeof(VerStep) },
    { 0x0005001010004000ull, true , true , "OSv0 (vWii Compat OS)", kJPN_3, sizeof(kJPN_3)/sizeof(VerStep) },
    { 0x00050010100040FFull, true , true , "OSv255 (Recovery OS)", kJPN_4, sizeof(kJPN_4)/sizeof(VerStep) },
    { 0x0005001010000200ull, false, false, "DRH Wireless Firmware", kJPN_5, sizeof(kJPN_5)/sizeof(VerStep) },
    { 0x0005001010043000ull, false, false, "GamePad Firmware", kJPN_6, sizeof(kJPN_6)/sizeof(VerStep) },
    { 0x0005001010044000ull, false, true , "GamePad Language Data", kJPN_7, sizeof(kJPN_7)/sizeof(VerStep) },
    { 0x0005001010040000ull, false, false, "Wii U Menu", kJPN_8, sizeof(kJPN_8)/sizeof(VerStep) },
    { 0x0005001010041000ull, false, false, "System Version Data", kJPN_9, sizeof(kJPN_9)/sizeof(VerStep) },
    { 0x0005001010045000ull, false, true , "System Updater", kJPN_10, sizeof(kJPN_10)/sizeof(VerStep) },
    { 0x0005001010047000ull, false, false, "System Settings", kJPN_11, sizeof(kJPN_11)/sizeof(VerStep) },
    { 0x0005001010048000ull, false, true , "Parental Controls", kJPN_12, sizeof(kJPN_12)/sizeof(VerStep) },
    { 0x0005001010049000ull, false, false, "User Settings", kJPN_13, sizeof(kJPN_13)/sizeof(VerStep) },
    { 0x000500101004A000ull, false, false, "Mii Maker", kJPN_14, sizeof(kJPN_14)/sizeof(VerStep) },
    { 0x000500101004B000ull, false, false, "Account Settings", kJPN_15, sizeof(kJPN_15)/sizeof(VerStep) },
    { 0x000500101004C000ull, false, true , "Daily Log", kJPN_16, sizeof(kJPN_16)/sizeof(VerStep) },
    { 0x000500101004D000ull, false, true , "Notifications", kJPN_17, sizeof(kJPN_17)/sizeof(VerStep) },
    { 0x000500101004E000ull, false, true , "Health & Safety", kJPN_18, sizeof(kJPN_18)/sizeof(VerStep) },
    { 0x000500101005A000ull, false, true , "Wii U Chat", kJPN_19, sizeof(kJPN_19)/sizeof(VerStep) },
    { 0x0005001010062000ull, false, true , "System Transfer", kJPN_20, sizeof(kJPN_20)/sizeof(VerStep) },
    { 0x0005001010066000ull, false, false, "ECO Process", kJPN_21, sizeof(kJPN_21)/sizeof(VerStep) },
    { 0x0005001B10042300ull, false, false, "System Exceptions", kJPN_22, sizeof(kJPN_22)/sizeof(VerStep) },
    { 0x0005001B10042400ull, false, false, "Shared System Fonts", kJPN_23, sizeof(kJPN_23)/sizeof(VerStep) },
    { 0x0005001B1004F000ull, false, false, "Software Keyboard Data", kJPN_24, sizeof(kJPN_24)/sizeof(VerStep) },
    { 0x0005001B10050000ull, false, false, "Device EULA", kJPN_25, sizeof(kJPN_25)/sizeof(VerStep) },
    { 0x0005001B10051000ull, false, false, "Error EULA Data", kJPN_26, sizeof(kJPN_26)/sizeof(VerStep) },
    { 0x0005001B10052000ull, false, false, "Country & Region Data", kJPN_27, sizeof(kJPN_27)/sizeof(VerStep) },
    { 0x0005001B10053000ull, false, true , "Browser Filter Data", kJPN_28, sizeof(kJPN_28)/sizeof(VerStep) },
    { 0x0005001B10054000ull, false, false, "SSL Root Certificates", kJPN_29, sizeof(kJPN_29)/sizeof(VerStep) },
    { 0x0005001B10056000ull, false, false, "Mii Resources (FFL)", kJPN_30, sizeof(kJPN_30)/sizeof(VerStep) },
    { 0x0005001B10057000ull, false, false, "System Sounds & Splash", kJPN_31, sizeof(kJPN_31)/sizeof(VerStep) },
    { 0x0005001B10058000ull, false, false, "DRM Resources", kJPN_32, sizeof(kJPN_32)/sizeof(VerStep) },
    { 0x0005001B10059000ull, false, true , "Electronic Manual Data", kJPN_33, sizeof(kJPN_33)/sizeof(VerStep) },
    { 0x0005001B1005C000ull, false, false, "eShop Country Data", kJPN_34, sizeof(kJPN_34)/sizeof(VerStep) },
    { 0x0005001B1005F000ull, false, false, "System Config Manifests", kJPN_35, sizeof(kJPN_35)/sizeof(VerStep) },
    { 0x0005001B10063000ull, false, true , "Migration Data", kJPN_36, sizeof(kJPN_36)/sizeof(VerStep) },
    { 0x0005001B10065000ull, false, true , "Telemetry Config", kJPN_37, sizeof(kJPN_37)/sizeof(VerStep) },
    { 0x0005001B10067000ull, false, true , "Environment Tokens", kJPN_38, sizeof(kJPN_38)/sizeof(VerStep) },
    { 0x0005001B10068000ull, false, false, "MCP Title Index", kJPN_39, sizeof(kJPN_39)/sizeof(VerStep) },
    { 0x0005001B10069000ull, false, true , "Quick Start Resources", kJPN_40, sizeof(kJPN_40)/sizeof(VerStep) },
    { 0x0005001B1006C000ull, false, true , "System Data 6C00", kJPN_41, sizeof(kJPN_41)/sizeof(VerStep) },
    { 0x0005003010010009ull, false, false, "HOME Menu Applet (OSv9)", kJPN_42, sizeof(kJPN_42)/sizeof(VerStep) },
    { 0x000500301001000Aull, false, false, "HOME Menu Applet", kJPN_43, sizeof(kJPN_43)/sizeof(VerStep) },
    { 0x0005003010011009ull, false, false, "Error Display Applet (OSv9)", kJPN_44, sizeof(kJPN_44)/sizeof(VerStep) },
    { 0x000500301001100Aull, false, false, "Error Display Applet", kJPN_45, sizeof(kJPN_45)/sizeof(VerStep) },
    { 0x00050030100110FFull, false, true , "Error Display Applet (OSv255)", kJPN_46, sizeof(kJPN_46)/sizeof(VerStep) },
    { 0x000500301001200Aull, false, false, "Internet Browser Applet", kJPN_47, sizeof(kJPN_47)/sizeof(VerStep) },
    { 0x000500301001300Aull, false, true , "Electronic Manual Applet", kJPN_48, sizeof(kJPN_48)/sizeof(VerStep) },
    { 0x000500301001400Aull, false, true , "eShop Applet", kJPN_49, sizeof(kJPN_49)/sizeof(VerStep) },
    { 0x000500301001500Aull, false, true , "Friend List Applet", kJPN_50, sizeof(kJPN_50)/sizeof(VerStep) },
    { 0x000500301001600Aull, false, true , "TVii Applet", kJPN_51, sizeof(kJPN_51)/sizeof(VerStep) },
    { 0x0005003010017009ull, false, true , "Overlay Applet (OSv9)", kJPN_52, sizeof(kJPN_52)/sizeof(VerStep) },
    { 0x000500301001700Aull, false, true , "Overlay Applet", kJPN_53, sizeof(kJPN_53)/sizeof(VerStep) },
    { 0x000500301001800Aull, false, true , "Download Management Applet", kJPN_54, sizeof(kJPN_54)/sizeof(VerStep) },
    { 0x000500301001900Aull, false, true , "Miiverse Applet", kJPN_55, sizeof(kJPN_55)/sizeof(VerStep) },
    { 0x000500301001A10Aull, false, true , "AOC Overlay Applet", kJPN_56, sizeof(kJPN_56)/sizeof(VerStep) },
    { 0x000500301006D00Aull, false, true , "amiibo Settings Applet", kJPN_57, sizeof(kJPN_57)/sizeof(VerStep) },
};

uint8_t RegionBit(Region r) {
    return (r == Region::JPN) ? kJPN : (r == Region::EUR) ? kEUR : kUSA;
}

int LatestReleaseIndex(Region r) {
    const uint8_t bit = RegionBit(r);
    for (int i = int(sizeof(kReleases) / sizeof(kReleases[0])) - 1; i >= 0; i--) {
        if (kReleases[i].regionMask & bit) return i;
    }
    return 0;
}

int ResolveReleaseIndex(Region r, const std::string& versionId) {
    if (versionId.empty()) return LatestReleaseIndex(r);
    std::string lower = versionId;
    for (char& c : lower) c = char(std::tolower(static_cast<unsigned char>(c)));
    if (lower == "latest") return LatestReleaseIndex(r);
    if (lower == "v0" || lower == "0" || lower == "launch" || lower == "1.0" || lower == "1.0.0" || lower == "1.0.1" || lower == "1.0.2") return 0;
    const uint8_t bit = RegionBit(r);
    for (int i = 0; i < int(sizeof(kReleases) / sizeof(kReleases[0])); i++) {
        if (lower == kReleases[i].id) {
            if (kReleases[i].regionMask & bit) return i;
            // If a region-specific release (e.g. 5.5.6 on EUR) was passed via CLI, snap to nearest earlier valid release.
            for (int j = i - 1; j >= 0; j--) if (kReleases[j].regionMask & bit) return j;
            return 0;
        }
    }
    return -1;
}

} // namespace

std::vector<FirmwareOption> AvailableFirmwareVersions(Region r) {
    const uint8_t bit = RegionBit(r);
    const int latest = LatestReleaseIndex(r);
    std::vector<FirmwareOption> out;
    for (int i = int(sizeof(kReleases) / sizeof(kReleases[0])) - 1; i >= 0; i--) {
        if (!(kReleases[i].regionMask & bit)) continue;
        std::string label = std::string(kReleases[i].id) + " (" + kReleases[i].date;
        if (i == latest) label += " — Latest";
        label += ")";
        out.push_back({ kReleases[i].id, std::move(label) });
    }
    return out;
}

std::vector<ManifestEntry> BuildFirmwareManifest(Region r, const std::string& versionId) {
    const int relIdx = ResolveReleaseIndex(r, versionId);
    if (relIdx < 0) return {};

    const TitleHistory* table = (r == Region::JPN) ? kTitlesJPN : (r == Region::EUR) ? kTitlesEUR : kTitlesUSA;
    const size_t count = (r == Region::JPN) ? (sizeof(kTitlesJPN) / sizeof(TitleHistory))
                       : (r == Region::EUR) ? (sizeof(kTitlesEUR) / sizeof(TitleHistory))
                                            : (sizeof(kTitlesUSA) / sizeof(TitleHistory));
    std::vector<ManifestEntry> out;
    out.reserve(count);
    for (size_t i = 0; i < count; i++) {
        const auto& t = table[i];
        int32_t ver = -1;
        for (uint8_t s = 0; s < t.count; s++) {
            if (int(t.steps[s].rel) <= relIdx) ver = int32_t(t.steps[s].ver);
            else break;
        }
        if (ver < 0) continue; // title did not exist yet in this firmware release
        out.push_back({ t.tid, ver, t.slc, t.optional, t.name });
    }
    return out;
}

std::vector<ManifestEntry> BuildVwiiManifest(Region r, const std::string& versionId) {
    const int relIdx = ResolveReleaseIndex(r, versionId);
    // Factory 1.0.x shipped without vWii installed (vWii was delivered in the Nov/Dec 2012 2.0.0/2.1.0 update).
    if (relIdx <= 0) return {};

    const int32_t regOff = (r == Region::JPN) ? 0 : (r == Region::EUR) ? 2 : 1;
    const uint64_t regByte = (r == Region::JPN) ? 0x4Aull : (r == Region::EUR) ? 0x50ull : 0x45ull; // 'J', 'P', 'E'

    // Exact NUS release-date-verified version progressions across Wii U firmware releases:
    //   vWii System Menu: 2.0.0=512+r, 4.0.0(7)=544+r, 5.2.0(16)=608+r
    const int32_t sysMenuVer = (relIdx >= 16) ? (608 + regOff) : (relIdx >= 7) ? (544 + regOff) : (512 + regOff);
    //   IOS59: 2.0.0=7201, 4.0.0(7)=8737, 4.1.0(11)=9249
    const int32_t ios59Ver   = (relIdx >= 11) ? 9249 : (relIdx >= 7) ? 8737 : 7201;
    //   IOS62: 2.0.0=6430, 5.0.0(12)=6686, 5.1.0(13)=6942
    const int32_t ios62Ver   = (relIdx >= 13) ? 6942 : (relIdx >= 12) ? 6686 : 6430;
    //   Wii Menu Manual (HCU*): 2.0.0=1, 2.1.0(2)=2, 4.0.0(7)=3 (4 on EUR), 5.0.0(12)=5
    const int32_t manualVer  = (relIdx >= 12) ? 5 : (relIdx >= 7) ? (r == Region::EUR ? 4 : 3) : (relIdx >= 2) ? 2 : 1;

    return {
        { 0x0000000700000002ull, sysMenuVer, true, false, "vWii System Menu" },
        { 0x0000000700000050ull, 7200, true, false, "vWii IOS80" },
        { 0x0000000700000009ull, 1290, true, false, "vWii IOS9" },
        { 0x000000070000000Cull,  782, true, false, "vWii IOS12" },
        { 0x000000070000000Dull, 1288, true, false, "vWii IOS13" },
        { 0x000000070000000Eull, 1288, true, false, "vWii IOS14" },
        { 0x000000070000000Full, 1288, true, false, "vWii IOS15" },
        { 0x0000000700000011ull, 1288, true, false, "vWii IOS17" },
        { 0x0000000700000015ull, 1295, true, false, "vWii IOS21" },
        { 0x0000000700000016ull, 1550, true, false, "vWii IOS22" },
        { 0x000000070000001Cull, 2063, true, false, "vWii IOS28" },
        { 0x000000070000001Full, 3864, true, false, "vWii IOS31" },
        { 0x0000000700000021ull, 3864, true, false, "vWii IOS33" },
        { 0x0000000700000022ull, 3864, true, false, "vWii IOS34" },
        { 0x0000000700000023ull, 3864, true, false, "vWii IOS35" },
        { 0x0000000700000024ull, 3864, true, false, "vWii IOS36" },
        { 0x0000000700000025ull, 5919, true, false, "vWii IOS37" },
        { 0x0000000700000026ull, 4380, true, false, "vWii IOS38" },
        { 0x0000000700000029ull, 3863, true, false, "vWii IOS41" },
        { 0x000000070000002Bull, 3863, true, false, "vWii IOS43" },
        { 0x000000070000002Dull, 3863, true, false, "vWii IOS45" },
        { 0x000000070000002Eull, 3863, true, false, "vWii IOS46" },
        { 0x0000000700000030ull, 4380, true, false, "vWii IOS48" },
        { 0x0000000700000035ull, 5919, true, false, "vWii IOS53" },
        { 0x0000000700000037ull, 5919, true, false, "vWii IOS55" },
        { 0x0000000700000038ull, 5918, true, false, "vWii IOS56" },
        { 0x0000000700000039ull, 6175, true, false, "vWii IOS57" },
        { 0x000000070000003Aull, 6432, true, false, "vWii IOS58" },
        { 0x000000070000003Bull, ios59Ver, true, false, "vWii IOS59" },
        { 0x000000070000003Eull, ios62Ver, true, false, "vWii IOS62" },
        { 0x0000000700000200ull,    7, true, false, "vWii BC-NAND" },
        { 0x0000000700000201ull,    1, true, false, "vWii BC-WFS" },
        { 0x0007000248414241ull,   21, true, false, "vWii Wii Shop Channel" },
        { 0x0007000248414341ull,    6, true, false, "vWii Mii Channel" },
        { 0x0007000248435500ull | regByte, manualVer, true, false, "vWii Menu Manual" },
        { 0x0007000248435641ull,    0, true, false, "vWii Return to Wii U Menu" },
        { 0x0007000848414C00ull | regByte, 2, true, false, "vWii EULA" },
        { 0x0007000848435A00ull | regByte, 31, true, false, "vWii System Channel" },
    };
}

} // namespace provision
