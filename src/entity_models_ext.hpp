#pragma once

// Extended vanilla Minecraft entity mesh templates (included inside tuff::vkc anonymous namespace in entity_mesher.cpp).
// Covers all remaining MC 1.20.1/26.x mobs, aquatic creatures, bosses, mounts, projectiles, and props.

inline uint32_t buildChickenTpl(TemplateLibrary& lib) {
  return lib.getOrBuild("chicken", [](MeshBuilder& mb) {
    mb.addMcBox({0, 15, -4}, {0, 0, 0}, {-2, -6, -2}, {4, 6, 3}, 0.0f, 0, 0, 64, 32);
    mb.addMcBox({0, 15, -4}, {0, 0, 0}, {-2, -4, -4}, {4, 2, 2}, 0.0f, 14, 0, 64, 32);
    mb.addMcBox({0, 15, -4}, {0, 0, 0}, {-1, -2, -3}, {2, 2, 2}, 0.0f, 14, 4, 64, 32);
    mb.addMcBox({0, 16, 0}, {90, 0, 0}, {-3, -4, -3}, {6, 8, 6}, 0.0f, 0, 9, 64, 32);
    mb.addMcBox({-4, 13, 0}, {0, 0, 0}, {0, 0, -3}, {1, 4, 6}, 0.0f, 24, 13, 64, 32);
    mb.addMcBox({4, 13, 0}, {0, 0, 0}, {-1, 0, -3}, {1, 4, 6}, 0.0f, 24, 13, 64, 32);
    mb.addMcBox({-2, 19, 1}, {0, 0, 0}, {-1, 0, -3}, {3, 5, 3}, 0.0f, 26, 0, 64, 32);
    mb.addMcBox({1, 19, 1}, {0, 0, 0}, {-1, 0, -3}, {3, 5, 3}, 0.0f, 26, 0, 64, 32);
  });
}

inline uint32_t buildHorseTpl(TemplateLibrary& lib, bool longEars) {
  return lib.getOrBuild(longEars ? "horse_donkey" : "horse", [=](MeshBuilder& mb) {
    // Body
    mb.addMcBox({0, 11, 5}, {0, 0, 0}, {-5, -8, -17}, {10, 10, 22}, 0.0f, 0, 32, 64, 64);
    // Neck + Head + Muzzle + Ears
    mb.addMcBox({0, 4, -10}, {30, 0, 0}, {-2.05f, -6, -2}, {4, 12, 7}, 0.0f, 0, 35, 64, 64);
    mb.addMcBox({0, 4, -10}, {30, 0, 0}, {-3, -11, -2}, {6, 5, 7}, 0.0f, 0, 13, 64, 64);
    mb.addMcBox({0, 4, -10}, {30, 0, 0}, {-2, -11, -7}, {4, 5, 5}, 0.0f, 0, 25, 64, 64);
    const float earH = longEars ? 7.0f : 3.0f;
    mb.addMcBox({0, 4, -10}, {30, 0, 0}, {-2.5f, -11 - earH, 3}, {2, earH, 1}, 0.0f, 19, 16, 64, 64);
    mb.addMcBox({0, 4, -10}, {30, 0, 0}, {0.5f, -11 - earH, 3}, {2, earH, 1}, 0.0f, 19, 16, 64, 64);
    // Mane + Tail
    mb.addMcBox({0, 4, -10}, {30, 0, 0}, {-1, -11, 5}, {2, 16, 2}, 0.0f, 56, 36, 64, 64);
    mb.addMcBox({0, 3, 14}, {30, 0, 0}, {-1.5f, 0, 0}, {3, 14, 4}, 0.0f, 42, 36, 64, 64);
    // 4 Legs
    mb.addMcBox({-3.5f, 13, -9}, {0, 0, 0}, {-2, 0, -2}, {4, 11, 4}, 0.0f, 48, 21, 64, 64);
    mb.addMcBox({3.5f, 13, -9}, {0, 0, 0}, {-2, 0, -2}, {4, 11, 4}, 0.0f, 48, 21, 64, 64, true);
    mb.addMcBox({-3.5f, 13, 7}, {0, 0, 0}, {-2, 0, -2}, {4, 11, 4}, 0.0f, 48, 21, 64, 64);
    mb.addMcBox({3.5f, 13, 7}, {0, 0, 0}, {-2, 0, -2}, {4, 11, 4}, 0.0f, 48, 21, 64, 64, true);
  });
}

inline uint32_t buildCatTpl(TemplateLibrary& lib) {
  return lib.getOrBuild("cat", [](MeshBuilder& mb) {
    mb.addMcBox({0, 15, -9}, {0, 0, 0}, {-2.5f, -2, -3}, {5, 4, 5}, 0.0f, 0, 0, 64, 32);
    mb.addMcBox({0, 15, -9}, {0, 0, 0}, {-1.5f, -0.01f, -4}, {3, 2, 2}, 0.0f, 0, 24, 64, 32);
    mb.addMcBox({0, 15, -9}, {0, 0, 0}, {-2, -3, 0}, {1, 1, 2}, 0.0f, 0, 10, 64, 32);
    mb.addMcBox({0, 15, -9}, {0, 0, 0}, {1, -3, 0}, {1, 1, 2}, 0.0f, 6, 10, 64, 32);
    mb.addMcBox({0, 12, -10}, {90, 0, 0}, {-2, 3, -8}, {4, 16, 6}, 0.0f, 20, 0, 64, 32);
    mb.addMcBox({0, 15, 8}, {52, 0, 0}, {-0.5f, 0, 0}, {1, 8, 1}, 0.0f, 0, 15, 64, 32);
    mb.addMcBox({-1.1f, 18, 5}, {0, 0, 0}, {-1, 0, -1}, {2, 6, 2}, 0.0f, 8, 13, 64, 32);
    mb.addMcBox({1.1f, 18, 5}, {0, 0, 0}, {-1, 0, -1}, {2, 6, 2}, 0.0f, 8, 13, 64, 32);
    mb.addMcBox({-1.2f, 14.1f, -5}, {0, 0, 0}, {-1, 0, -1}, {2, 10, 2}, 0.0f, 40, 0, 64, 32);
    mb.addMcBox({1.2f, 14.1f, -5}, {0, 0, 0}, {-1, 0, -1}, {2, 10, 2}, 0.0f, 40, 0, 64, 32);
  });
}

inline uint32_t buildSpiderTpl(TemplateLibrary& lib) {
  return lib.getOrBuild("spider", [](MeshBuilder& mb) {
    mb.addMcBox({0, 15, -3}, {0, 0, 0}, {-4, -4, -8}, {8, 8, 8}, 0.0f, 32, 4, 64, 32);
    mb.addMcBox({0, 15, 0}, {0, 0, 0}, {-3, -3, -3}, {6, 6, 6}, 0.0f, 0, 0, 64, 32);
    mb.addMcBox({0, 15, 9}, {0, 0, 0}, {-5, -4, -6}, {10, 8, 12}, 0.0f, 0, 12, 64, 32);
    const float yAng[4] = {45.0f, 22.0f, -22.0f, -45.0f};
    const float zPos[4] = {-1.0f, 0.0f, 1.0f, 2.0f};
    for (int i = 0; i < 4; ++i) {
      mb.addMcBox({-4, 15, zPos[i]}, {0, yAng[i], -35}, {-15, -1, -1}, {16, 2, 2}, 0.0f, 18, 0, 64, 32);
      mb.addMcBox({4, 15, zPos[i]}, {0, -yAng[i], 35}, {-1, -1, -1}, {16, 2, 2}, 0.0f, 18, 0, 64, 32);
    }
  });
}

inline uint32_t buildEndermanTpl(TemplateLibrary& lib) {
  return lib.getOrBuild("enderman", [](MeshBuilder& mb) {
    mb.addMcBox({0, -14, 0}, {0, 0, 0}, {-4, -8, -4}, {8, 8, 8}, 0.0f, 0, 0, 64, 32);
    mb.addMcBox({0, -14, 0}, {0, 0, 0}, {-4, 0, -2}, {8, 12, 4}, 0.0f, 32, 16, 64, 32);
    mb.addMcBox({-5, -12, 0}, {0, 0, 0}, {-1, -2, -1}, {2, 30, 2}, 0.0f, 56, 0, 64, 32);
    mb.addMcBox({5, -12, 0}, {0, 0, 0}, {-1, -2, -1}, {2, 30, 2}, 0.0f, 56, 0, 64, 32, true);
    mb.addMcBox({-2, -2, 0}, {0, 0, 0}, {-1, 0, -1}, {2, 30, 2}, 0.0f, 56, 0, 64, 32);
    mb.addMcBox({2, -2, 0}, {0, 0, 0}, {-1, 0, -1}, {2, 30, 2}, 0.0f, 56, 0, 64, 32, true);
  });
}

inline uint32_t buildIronGolemTpl(TemplateLibrary& lib) {
  return lib.getOrBuild("iron_golem", [](MeshBuilder& mb) {
    mb.addMcBox({0, -7, -2}, {0, 0, 0}, {-4, -12, -5.5f}, {8, 10, 8}, 0.0f, 0, 0, 128, 128);
    mb.addMcBox({0, -7, -2}, {0, 0, 0}, {-1, -5, -7.5f}, {2, 4, 2}, 0.0f, 24, 0, 128, 128);
    mb.addMcBox({0, -7, 0}, {0, 0, 0}, {-9, -2, -6}, {18, 12, 11}, 0.0f, 0, 40, 128, 128);
    mb.addMcBox({0, -7, 0}, {0, 0, 0}, {-4.5f, 10, -3}, {9, 5, 6}, 0.0f, 0, 70, 128, 128);
    mb.addMcBox({0, -7, 0}, {0, 0, 0}, {-13, -2.5f, -3}, {4, 30, 6}, 0.0f, 60, 21, 128, 128);
    mb.addMcBox({0, -7, 0}, {0, 0, 0}, {9, -2.5f, -3}, {4, 30, 6}, 0.0f, 60, 58, 128, 128);
    mb.addMcBox({-4, 11, 0}, {0, 0, 0}, {-3.5f, -3, -3}, {6, 16, 5}, 0.0f, 37, 0, 128, 128);
    mb.addMcBox({5, 11, 0}, {0, 0, 0}, {-3.5f, -3, -3}, {6, 16, 5}, 0.0f, 60, 0, 128, 128, true);
  });
}

inline uint32_t buildSnowGolemTpl(TemplateLibrary& lib) {
  return lib.getOrBuild("snow_golem", [](MeshBuilder& mb) {
    mb.addMcBox({0, 4, 0}, {0, 0, 0}, {-4, -8, -4}, {8, 8, 8}, 0.0f, 0, 0, 64, 64);
    mb.addMcBox({0, 13, 0}, {0, 0, 0}, {-5, -10, -5}, {10, 10, 10}, 0.0f, 0, 16, 64, 64);
    mb.addMcBox({0, 24, 0}, {0, 0, 0}, {-6, -12, -6}, {12, 12, 12}, 0.0f, 0, 36, 64, 64);
    mb.addMcBox({-5, 6, 0}, {0, 0, -25}, {-12, 0, -1}, {12, 2, 2}, 0.0f, 32, 0, 64, 64);
    mb.addMcBox({5, 6, 0}, {0, 0, 25}, {0, 0, -1}, {12, 2, 2}, 0.0f, 32, 0, 64, 64);
  });
}

inline uint32_t buildWitchTpl(TemplateLibrary& lib) {
  return lib.getOrBuild("witch", [](MeshBuilder& mb) {
    mb.addMcBox({0, 0, 0}, {0, 0, 0}, {-4, -10, -4}, {8, 10, 8}, 0.0f, 0, 0, 64, 128);
    mb.addMcBox({0, 0, 0}, {0, 0, 0}, {-1, -3, -6}, {2, 4, 2}, 0.0f, 24, 0, 64, 128);
    // Iconic witch hat (3 stacked tiers)
    mb.addMcBox({0, -10, 0}, {0, 0, 0}, {-5, -2, -5}, {10, 2, 10}, 0.0f, 0, 64, 64, 128);
    mb.addMcBox({0, -12, 0}, {-4, 0, 2}, {-3.5f, -4, -3.5f}, {7, 4, 7}, 0.0f, 0, 76, 64, 128);
    mb.addMcBox({0, -16, 0}, {-8, 0, 4}, {-2, -4, -2}, {4, 4, 4}, 0.0f, 0, 87, 64, 128);
    mb.addMcBox({0, 0, 0}, {0, 0, 0}, {-4, 0, -3}, {8, 12, 6}, 0.0f, 16, 20, 64, 128);
    mb.addMcBox({0, 0, 0}, {0, 0, 0}, {-4, 0, -3}, {8, 20, 6}, 0.5f, 0, 38, 64, 128);
    mb.addMcBox({0, 3, -1}, {-43, 0, 0}, {-8, -2, -2}, {4, 8, 4}, 0.0f, 44, 22, 64, 128);
    mb.addMcBox({0, 3, -1}, {-43, 0, 0}, {4, -2, -2}, {4, 8, 4}, 0.0f, 44, 22, 64, 128, true);
    mb.addMcBox({0, 3, -1}, {-43, 0, 0}, {-4, 2, -2}, {8, 4, 4}, 0.0f, 40, 38, 64, 128);
    mb.addMcBox({-2, 12, 0}, {0, 0, 0}, {-2, 0, -2}, {4, 12, 4}, 0.0f, 0, 22, 64, 128);
    mb.addMcBox({2, 12, 0}, {0, 0, 0}, {-2, 0, -2}, {4, 12, 4}, 0.0f, 0, 22, 64, 128, true);
  });
}

inline uint32_t buildBeeTpl(TemplateLibrary& lib) {
  return lib.getOrBuild("bee", [](MeshBuilder& mb) {
    mb.addMcBox({0, 19, 0}, {0, 0, 0}, {-3.5f, -4, -5}, {7, 7, 10}, 0.0f, 0, 0, 64, 64);
    mb.addMcBox({-1.5f, 15, -3}, {0, 0, -20}, {-9, 0, 0}, {9, 0.2f, 6}, 0.0f, 0, 18, 64, 64);
    mb.addMcBox({1.5f, 15, -3}, {0, 0, 20}, {0, 0, 0}, {9, 0.2f, 6}, 0.0f, 0, 18, 64, 64, true);
    mb.addMcBox({0, 22, -2}, {0, 0, 0}, {-2.5f, 0, 0}, {5, 2, 1}, 0.0f, 26, 1, 64, 64);
    mb.addMcBox({0, 22, 0}, {0, 0, 0}, {-2.5f, 0, 0}, {5, 2, 1}, 0.0f, 26, 3, 64, 64);
    mb.addMcBox({0, 22, 2}, {0, 0, 0}, {-2.5f, 0, 0}, {5, 2, 1}, 0.0f, 26, 5, 64, 64);
  });
}

inline uint32_t buildBatTpl(TemplateLibrary& lib) {
  return lib.getOrBuild("bat", [](MeshBuilder& mb) {
    mb.addMcBox({0, 17, 0}, {0, 0, 0}, {-2, -3, -1}, {4, 3, 2}, 0.0f, 3, 7, 32, 32);
    mb.addMcBox({0, 17, 0}, {0, 0, 0}, {-1.5f, 0, -1}, {3, 5, 2}, 0.0f, 0, 0, 32, 32);
    mb.addMcBox({-1.5f, 17, 0}, {0, 25, 0}, {-8, -2, 0}, {8, 8, 0.2f}, 0.0f, 12, 0, 32, 32);
    mb.addMcBox({1.5f, 17, 0}, {0, -25, 0}, {0, -2, 0}, {8, 8, 0.2f}, 0.0f, 12, 7, 32, 32);
  });
}

inline uint32_t buildParrotTpl(TemplateLibrary& lib) {
  return lib.getOrBuild("parrot", [](MeshBuilder& mb) {
    mb.addMcBox({0, 16, -0.5f}, {0, 0, 0}, {-1, -1.5f, -1}, {2, 3, 2}, 0.0f, 2, 2, 32, 32);
    mb.addMcBox({0, 16, -0.5f}, {0, 0, 0}, {-0.5f, -1, -2.5f}, {1, 2, 2}, 0.0f, 11, 7, 32, 32);
    mb.addMcBox({0, 16.5f, -3}, {25, 0, 0}, {-1.5f, 0, -1.5f}, {3, 6, 3}, 0.0f, 2, 8, 32, 32);
    mb.addMcBox({-1.5f, 16.9f, -2.7f}, {25, 0, 0}, {-0.5f, 0, -1.5f}, {1, 5, 3}, 0.0f, 19, 8, 32, 32);
    mb.addMcBox({1.5f, 16.9f, -2.7f}, {25, 0, 0}, {-0.5f, 0, -1.5f}, {1, 5, 3}, 0.0f, 19, 8, 32, 32);
    mb.addMcBox({0, 21.1f, 1.2f}, {55, 0, 0}, {-1.5f, -1, -1}, {3, 4, 1}, 0.0f, 22, 1, 32, 32);
    mb.addMcBox({-1, 22, -1}, {0, 0, 0}, {-0.5f, 0, -0.5f}, {1, 2, 1}, 0.0f, 14, 18, 32, 32);
    mb.addMcBox({1, 22, -1}, {0, 0, 0}, {-0.5f, 0, -0.5f}, {1, 2, 1}, 0.0f, 14, 18, 32, 32);
  });
}

inline uint32_t buildRabbitTpl(TemplateLibrary& lib) {
  return lib.getOrBuild("rabbit", [](MeshBuilder& mb) {
    mb.addMcBox({0, 16, -1}, {0, 0, 0}, {-2.5f, -4, -5}, {5, 4, 5}, 0.0f, 32, 0, 64, 64);
    mb.addMcBox({0, 16, -1}, {0, -15, 0}, {-2.5f, -9, -1}, {2, 5, 1}, 0.0f, 52, 0, 64, 64);
    mb.addMcBox({0, 16, -1}, {0, 15, 0}, {0.5f, -9, -1}, {2, 5, 1}, 0.0f, 58, 0, 64, 64);
    mb.addMcBox({0, 19, 8}, {-20, 0, 0}, {-3, -2, -10}, {6, 5, 10}, 0.0f, 0, 0, 64, 64);
    mb.addMcBox({0, 20.25f, 7}, {-20, 0, 0}, {-1.5f, -1.5f, 0}, {3, 3, 2}, 0.0f, 52, 6, 64, 64);
    mb.addMcBox({-3, 17, -1}, {0, 0, 0}, {-1, 0, -1}, {2, 7, 2}, 0.0f, 8, 15, 64, 64);
    mb.addMcBox({3, 17, -1}, {0, 0, 0}, {-1, 0, -1}, {2, 7, 2}, 0.0f, 0, 15, 64, 64);
    mb.addMcBox({-3, 21.5f, 4}, {0, 0, 0}, {-1, 0, -3.5f}, {2, 2.5f, 7}, 0.0f, 26, 24, 64, 64);
    mb.addMcBox({3, 21.5f, 4}, {0, 0, 0}, {-1, 0, -3.5f}, {2, 2.5f, 7}, 0.0f, 8, 24, 64, 64);
  });
}

inline uint32_t buildPolarBearTpl(TemplateLibrary& lib) {
  return lib.getOrBuild("polar_bear", [](MeshBuilder& mb) {
    mb.addMcBox({0, 10, -16}, {0, 0, 0}, {-3.5f, -3, -3}, {7, 7, 7}, 0.0f, 0, 0, 128, 64);
    mb.addMcBox({0, 10, -16}, {0, 0, 0}, {-2.5f, 1, -6}, {5, 3, 3}, 0.0f, 0, 44, 128, 64);
    mb.addMcBox({0, 10, -16}, {0, 0, 0}, {-4.5f, -4, -1}, {2, 2, 1}, 0.0f, 26, 0, 128, 64);
    mb.addMcBox({0, 10, -16}, {0, 0, 0}, {2.5f, -4, -1}, {2, 2, 1}, 0.0f, 26, 0, 128, 64);
    mb.addMcBox({-2, 9, 12}, {90, 0, 0}, {-5, -25, -7}, {14, 14, 11}, 0.0f, 0, 19, 128, 64);
    mb.addMcBox({-2, 9, 12}, {90, 0, 0}, {-4, -11, -7}, {12, 12, 10}, 0.0f, 39, 0, 128, 64);
    mb.addMcBox({-4.5f, 14, 6}, {0, 0, 0}, {-2, 0, -2}, {4, 10, 8}, 0.0f, 50, 22, 128, 64);
    mb.addMcBox({4.5f, 14, 6}, {0, 0, 0}, {-2, 0, -2}, {4, 10, 8}, 0.0f, 50, 22, 128, 64);
    mb.addMcBox({-3.5f, 14, -8}, {0, 0, 0}, {-2, 0, -2}, {4, 10, 6}, 0.0f, 50, 40, 128, 64);
    mb.addMcBox({3.5f, 14, -8}, {0, 0, 0}, {-2, 0, -2}, {4, 10, 6}, 0.0f, 50, 40, 128, 64);
  });
}

inline uint32_t buildTurtleTpl(TemplateLibrary& lib) {
  return lib.getOrBuild("turtle", [](MeshBuilder& mb) {
    mb.addMcBox({0, 19, -10}, {0, 0, 0}, {-3, -1, -3}, {6, 5, 6}, 0.0f, 3, 0, 128, 64);
    mb.addMcBox({0, 11, -10}, {90, 0, 0}, {-9.5f, 3, -10}, {19, 20, 6}, 0.0f, 7, 37, 128, 64);
    mb.addMcBox({-5.5f, 22, 11}, {0, 0, 0}, {-2, 0, 0}, {4, 1, 10}, 0.0f, 1, 23, 128, 64);
    mb.addMcBox({5.5f, 22, 11}, {0, 0, 0}, {-2, 0, 0}, {4, 1, 10}, 0.0f, 1, 12, 128, 64);
    mb.addMcBox({-5, 21, -4}, {0, 0, 0}, {-13, 0, -2}, {13, 1, 5}, 0.0f, 27, 30, 128, 64);
    mb.addMcBox({5, 21, -4}, {0, 0, 0}, {0, 0, -2}, {13, 1, 5}, 0.0f, 27, 24, 128, 64);
  });
}

inline uint32_t buildDolphinTpl(TemplateLibrary& lib) {
  return lib.getOrBuild("dolphin", [](MeshBuilder& mb) {
    mb.addMcBox({0, 20, -3}, {0, 0, 0}, {-4, -7, 0}, {8, 7, 13}, 0.0f, 22, 0, 64, 64);
    mb.addMcBox({0, 16, -3}, {0, 0, 0}, {-4, -3, -6}, {8, 7, 6}, 0.0f, 0, 0, 64, 64);
    mb.addMcBox({0, 18, -9}, {0, 0, 0}, {-1, -1, -4}, {2, 2, 4}, 0.0f, 0, 13, 64, 64);
    mb.addMcBox({0, 13, 3}, {60, 0, 0}, {-0.5f, 0, 0}, {1, 4, 5}, 0.0f, 51, 0, 64, 64);
    mb.addMcBox({0, 18, 10}, {0, 0, 0}, {-2, -2, 0}, {4, 5, 11}, 0.0f, 0, 19, 64, 64);
    mb.addMcBox({0, 18, 20}, {0, 0, 0}, {-5, -0.5f, -1}, {10, 1, 6}, 0.0f, 19, 20, 64, 64);
    mb.addMcBox({-4, 19, 2}, {0, -30, 25}, {-7, 0, -2}, {7, 1, 4}, 0.0f, 48, 20, 64, 64);
    mb.addMcBox({4, 19, 2}, {0, 30, -25}, {0, 0, -2}, {7, 1, 4}, 0.0f, 48, 20, 64, 64, true);
  });
}

inline uint32_t buildSquidTpl(TemplateLibrary& lib) {
  return lib.getOrBuild("squid", [](MeshBuilder& mb) {
    mb.addMcBox({0, 8, 0}, {0, 0, 0}, {-6, -8, -6}, {12, 16, 12}, 0.0f, 0, 0, 64, 32);
    for (int i = 0; i < 8; ++i) {
      const float ang = static_cast<float>(i) * 45.0f;
      const float rad = ang * kDegToRad;
      mb.addMcBox({std::cos(rad) * 5.0f, 16.0f, std::sin(rad) * 5.0f},
                  {18.0f, -ang + 90.0f, 0.0f}, {-1, 0, -1}, {2, 16, 2}, 0.0f, 48, 0, 64, 32);
    }
  });
}

inline uint32_t buildFishTpl(TemplateLibrary& lib, const std::string& key,
                             glm::vec3 bodySize, glm::vec2 bodyUv,
                             glm::vec3 tailSize, glm::vec2 tailUv,
                             float texW, float texH) {
  return lib.getOrBuild(key, [=](MeshBuilder& mb) {
    mb.addMcBox({0, 21, 0}, {0, 0, 0},
                {-bodySize.x * 0.5f, -bodySize.y * 0.5f, -bodySize.z * 0.5f},
                bodySize, 0.0f, bodyUv.x, bodyUv.y, texW, texH);
    mb.addMcBox({0, 21, bodySize.z * 0.5f}, {0, 0, 0},
                {-tailSize.x * 0.5f, -tailSize.y * 0.5f, 0.0f},
                tailSize, 0.0f, tailUv.x, tailUv.y, texW, texH);
  });
}

inline uint32_t buildAxolotlTpl(TemplateLibrary& lib) {
  return lib.getOrBuild("axolotl", [](MeshBuilder& mb) {
    mb.addMcBox({0, 19, -5}, {0, 0, 0}, {-4, -3, -5}, {8, 5, 5}, 0.0f, 0, 1, 64, 64);
    mb.addMcBox({0, 19, -5}, {0, 0, 0}, {-4, -6, -1}, {8, 3, 0.2f}, 0.0f, 3, 37, 64, 64);
    mb.addMcBox({-4, 19, -6}, {0, 0, 0}, {-3, -5, 0}, {3, 7, 0.2f}, 0.0f, 0, 40, 64, 64);
    mb.addMcBox({4, 19, -6}, {0, 0, 0}, {0, -5, 0}, {3, 7, 0.2f}, 0.0f, 11, 40, 64, 64);
    mb.addMcBox({0, 20, 0}, {0, 0, 0}, {-4, -2, -5}, {8, 4, 10}, 0.0f, 0, 11, 64, 64);
    mb.addMcBox({0, 20, 5}, {0, 0, 0}, {0, -3, 0}, {0.2f, 5, 12}, 0.0f, 2, 19, 64, 64);
    mb.addMcBox({-4, 21, -3}, {0, 0, 20}, {-1, 0, -1}, {3, 5, 1}, 0.0f, 2, 13, 64, 64);
    mb.addMcBox({4, 21, -3}, {0, 0, -20}, {-2, 0, -1}, {3, 5, 1}, 0.0f, 2, 13, 64, 64);
    mb.addMcBox({-4, 21, 3}, {0, 0, 20}, {-1, 0, -1}, {3, 5, 1}, 0.0f, 2, 13, 64, 64);
    mb.addMcBox({4, 21, 3}, {0, 0, -20}, {-2, 0, -1}, {3, 5, 1}, 0.0f, 2, 13, 64, 64);
  });
}

inline uint32_t buildFrogTpl(TemplateLibrary& lib) {
  return lib.getOrBuild("frog", [](MeshBuilder& mb) {
    mb.addMcBox({0, 22, 0}, {0, 0, 0}, {-3.5f, -2, -4}, {7, 3, 9}, 0.0f, 3, 1, 48, 48);
    mb.addMcBox({0, 20, 0}, {0, 0, 0}, {-3.5f, -2, -4}, {7, 3, 9}, 0.0f, 23, 13, 48, 48);
    mb.addMcBox({-2.5f, 17, -2}, {0, 0, 0}, {-1.5f, -1, -1.5f}, {3, 2, 3}, 0.0f, 0, 0, 48, 48);
    mb.addMcBox({2.5f, 17, -2}, {0, 0, 0}, {-1.5f, -1, -1.5f}, {3, 2, 3}, 0.0f, 0, 5, 48, 48);
    mb.addMcBox({-4, 21, -3}, {0, 0, 0}, {-1, 0, -1}, {2, 3, 3}, 0.0f, 0, 32, 48, 48);
    mb.addMcBox({4, 21, -3}, {0, 0, 0}, {-1, 0, -1}, {2, 3, 3}, 0.0f, 0, 38, 48, 48);
    mb.addMcBox({-4, 21, 3}, {0, 0, 0}, {-1, 0, -2}, {3, 3, 4}, 0.0f, 14, 25, 48, 48);
    mb.addMcBox({4, 21, 3}, {0, 0, 0}, {-2, 0, -2}, {3, 3, 4}, 0.0f, 0, 25, 48, 48);
  });
}

inline uint32_t buildCamelTpl(TemplateLibrary& lib) {
  return lib.getOrBuild("camel", [](MeshBuilder& mb) {
    mb.addMcBox({0, 4, 0}, {0, 0, 0}, {-7.5f, -12, -12}, {15, 12, 27}, 0.0f, 0, 25, 128, 128);
    mb.addMcBox({0, -8, 1}, {0, 0, 0}, {-4.5f, -5, -5.5f}, {9, 5, 11}, 0.0f, 74, 0, 128, 128);
    mb.addMcBox({0, -3, -12}, {0, 0, 0}, {-3.5f, -14, -7}, {7, 14, 7}, 0.0f, 60, 24, 128, 128);
    mb.addMcBox({0, -17, -12}, {0, 0, 0}, {-3.5f, -7, -10}, {7, 7, 10}, 0.0f, 21, 0, 128, 128);
    mb.addMcBox({0, -17, -12}, {0, 0, 0}, {-2.5f, -5, -16}, {5, 5, 6}, 0.0f, 50, 0, 128, 128);
    mb.addMcBox({-4.9f, 1, -10}, {0, 0, 0}, {-2.5f, 0, -2.5f}, {5, 23, 5}, 0.0f, 0, 26, 128, 128);
    mb.addMcBox({4.9f, 1, -10}, {0, 0, 0}, {-2.5f, 0, -2.5f}, {5, 23, 5}, 0.0f, 0, 0, 128, 128);
    mb.addMcBox({-4.9f, 1, 10}, {0, 0, 0}, {-2.5f, 0, -2.5f}, {5, 23, 5}, 0.0f, 94, 16, 128, 128);
    mb.addMcBox({4.9f, 1, 10}, {0, 0, 0}, {-2.5f, 0, -2.5f}, {5, 23, 5}, 0.0f, 58, 16, 128, 128);
  });
}

inline uint32_t buildSnifferTpl(TemplateLibrary& lib) {
  return lib.getOrBuild("sniffer", [](MeshBuilder& mb) {
    mb.addMcBox({0, 5, 0}, {0, 0, 0}, {-12.5f, -14, -20}, {25, 24, 40}, 0.0f, 62, 0, 192, 192);
    mb.addMcBox({0, 6.5f, -20}, {0, 0, 0}, {-6.5f, -7.5f, -11.5f}, {13, 14, 11}, 0.0f, 8, 15, 192, 192);
    mb.addMcBox({0, 6.5f, -20}, {0, 0, 0}, {-6.5f, -4.5f, -20.5f}, {13, 9, 9}, 0.0f, 10, 45, 192, 192);
    mb.addMcBox({-6.5f, 2, -20}, {0, 0, 15}, {-1, 0, -3}, {1, 14, 7}, 0.0f, 48, 0, 192, 192);
    mb.addMcBox({6.5f, 2, -20}, {0, 0, -15}, {0, 0, -3}, {1, 14, 7}, 0.0f, 2, 0, 192, 192);
    const float lz[3] = {-13.0f, 0.0f, 13.0f};
    for (int i = 0; i < 3; ++i) {
      mb.addMcBox({-7.5f, 14, lz[i]}, {0, 0, 0}, {-3.5f, 0, -4}, {7, 10, 8}, 0.0f, 32, 87, 192, 192);
      mb.addMcBox({7.5f, 14, lz[i]}, {0, 0, 0}, {-3.5f, 0, -4}, {7, 10, 8}, 0.0f, 0, 87, 192, 192);
    }
  });
}

inline uint32_t buildStriderTpl(TemplateLibrary& lib) {
  return lib.getOrBuild("strider", [](MeshBuilder& mb) {
    mb.addMcBox({0, 1, 0}, {0, 0, 0}, {-8, -6, -8}, {16, 14, 16}, 0.0f, 0, 0, 64, 128);
    mb.addMcBox({-4, 8, 0}, {0, 0, 0}, {-2, 0, -2}, {4, 16, 4}, 0.0f, 0, 32, 64, 128);
    mb.addMcBox({4, 8, 0}, {0, 0, 0}, {-2, 0, -2}, {4, 16, 4}, 0.0f, 0, 55, 64, 128);
    for (int i = 0; i < 3; ++i) {
      const float y = -3.0f + i * 3.5f;
      mb.addMcBox({-8, y, 0}, {0, 0, -45}, {-12, 0, -8}, {12, 0.2f, 16}, 0.0f, 4, 33, 64, 128);
      mb.addMcBox({8, y, 0}, {0, 0, 45}, {0, 0, -8}, {12, 0.2f, 16}, 0.0f, 4, 33, 64, 128, true);
    }
  });
}

inline uint32_t buildHoglinTpl(TemplateLibrary& lib) {
  return lib.getOrBuild("hoglin", [](MeshBuilder& mb) {
    mb.addMcBox({0, 7, 0}, {0, 0, 0}, {-8, -7, -13}, {16, 14, 26}, 0.0f, 1, 1, 128, 64);
    mb.addMcBox({0, 2, -12}, {50, 0, 0}, {-7, -3, -19}, {14, 6, 19}, 0.0f, 61, 1, 128, 64);
    mb.addMcBox({-6, 4, -22}, {0, 0, 0}, {-1, -4, -1}, {2, 6, 2}, 0.0f, 10, 13, 128, 64);
    mb.addMcBox({6, 4, -22}, {0, 0, 0}, {-1, -4, -1}, {2, 6, 2}, 0.0f, 1, 13, 128, 64);
    mb.addMcBox({-4, 10, -8.5f}, {0, 0, 0}, {-3, 0, -2}, {6, 14, 6}, 0.0f, 66, 42, 128, 64);
    mb.addMcBox({4, 10, -8.5f}, {0, 0, 0}, {-3, 0, -2}, {6, 14, 6}, 0.0f, 41, 42, 128, 64);
    mb.addMcBox({-4.5f, 13, 10}, {0, 0, 0}, {-2.5f, 0, -2.5f}, {5, 11, 5}, 0.0f, 21, 45, 128, 64);
    mb.addMcBox({4.5f, 13, 10}, {0, 0, 0}, {-2.5f, 0, -2.5f}, {5, 11, 5}, 0.0f, 0, 45, 128, 64);
  });
}

inline uint32_t buildRavagerTpl(TemplateLibrary& lib) {
  return lib.getOrBuild("ravager", [](MeshBuilder& mb) {
    mb.addMcBox({0, 1, 2}, {90, 0, 0}, {-7, -10, -7}, {14, 16, 20}, 0.0f, 0, 55, 128, 128);
    mb.addMcBox({0, 1, 2}, {90, 0, 0}, {-6, 6, -7}, {12, 13, 18}, 0.0f, 0, 91, 128, 128);
    mb.addMcBox({0, -4, -14}, {0, 0, 0}, {-8, -10, -14}, {16, 18, 16}, 0.0f, 0, 0, 128, 128);
    mb.addMcBox({0, -4, -14}, {0, 0, 0}, {-2, 2, -18}, {4, 8, 4}, 0.0f, 0, 0, 128, 128);
    mb.addMcBox({-8, -8, -18}, {60, 0, 0}, {-2, -14, -2}, {2, 14, 4}, 0.0f, 74, 55, 128, 128);
    mb.addMcBox({8, -8, -18}, {60, 0, 0}, {0, -14, -2}, {2, 14, 4}, 0.0f, 74, 55, 128, 128, true);
    mb.addMcBox({-8, -13, -5}, {0, 0, 0}, {-4, 0, -4}, {8, 37, 8}, 0.0f, 64, 0, 128, 128);
    mb.addMcBox({8, -13, -5}, {0, 0, 0}, {-4, 0, -4}, {8, 37, 8}, 0.0f, 64, 0, 128, 128, true);
    mb.addMcBox({-8, -13, 18}, {0, 0, 0}, {-4, 0, -4}, {8, 37, 8}, 0.0f, 96, 0, 128, 128);
    mb.addMcBox({8, -13, 18}, {0, 0, 0}, {-4, 0, -4}, {8, 37, 8}, 0.0f, 96, 0, 128, 128, true);
  });
}

inline uint32_t buildBlazeTpl(TemplateLibrary& lib) {
  return lib.getOrBuild("blaze", [](MeshBuilder& mb) {
    mb.addMcBox({0, 4, 0}, {0, 0, 0}, {-4, -4, -4}, {8, 8, 8}, 0.0f, 0, 0, 64, 32);
    for (int i = 0; i < 4; ++i) {
      const float a = i * 90.0f * kDegToRad;
      mb.addMcBox({std::cos(a) * 9.0f, 2.0f, std::sin(a) * 9.0f}, {0, 0, 0}, {-1, 0, -1}, {2, 8, 2}, 0.0f, 0, 16, 64, 32);
    }
    for (int i = 0; i < 4; ++i) {
      const float a = (i * 90.0f + 45.0f) * kDegToRad;
      mb.addMcBox({std::cos(a) * 7.0f, 8.0f, std::sin(a) * 7.0f}, {0, 0, 0}, {-1, 0, -1}, {2, 8, 2}, 0.0f, 0, 16, 64, 32);
    }
    for (int i = 0; i < 4; ++i) {
      const float a = (i * 90.0f + 22.5f) * kDegToRad;
      mb.addMcBox({std::cos(a) * 5.0f, 15.0f, std::sin(a) * 5.0f}, {0, 0, 0}, {-1, 0, -1}, {2, 8, 2}, 0.0f, 0, 16, 64, 32);
    }
  });
}

inline uint32_t buildGhastTpl(TemplateLibrary& lib) {
  return lib.getOrBuild("ghast", [](MeshBuilder& mb) {
    // 26.2 ghast.png is 128x64 (2x scaled classic 64x32 -> base cube 16x16x16 at UV(0,0) scaled 4x in world)
    mb.addMcBox({0, 16, 0}, {0, 0, 0}, {-8, -8, -8}, {16, 16, 16}, 0.0f, 0, 0, 64, 32);
    const float tx[9] = {-5, 0, 5, -5, 0, 5, -5, 0, 5};
    const float tz[9] = {-5, -5, -5, 0, 0, 0, 5, 5, 5};
    const float th[9] = {9, 11, 8, 12, 10, 11, 9, 13, 8};
    for (int i = 0; i < 9; ++i) {
      mb.addMcBox({tx[i], 23, tz[i]}, {0, 0, 0}, {-1, 0, -1}, {2, th[i], 2}, 0.0f, 0, 0, 64, 32);
    }
  });
}

inline uint32_t buildShulkerTpl(TemplateLibrary& lib) {
  return lib.getOrBuild("shulker", [](MeshBuilder& mb) {
    mb.addMcBox({0, 24, 0}, {0, 0, 0}, {-8, -8, -8}, {16, 8, 16}, 0.0f, 0, 28, 64, 64);
    mb.addMcBox({0, 16, 0}, {0, 0, 0}, {-8, -8, -8}, {16, 12, 16}, 0.0f, 0, 0, 64, 64);
    mb.addMcBox({0, 18, 0}, {0, 0, 0}, {-3, -3, -3}, {6, 6, 6}, 0.0f, 0, 52, 64, 64);
  });
}

inline uint32_t buildSilverfishTpl(TemplateLibrary& lib, bool isEndermite) {
  return lib.getOrBuild(isEndermite ? "endermite" : "silverfish", [=](MeshBuilder& mb) {
    if (isEndermite) {
      mb.addMcBox({0, 22, -3.5f}, {0, 0, 0}, {-2, -1, -1.5f}, {4, 3, 2}, 0.0f, 0, 0, 64, 32);
      mb.addMcBox({0, 21, 0}, {0, 0, 0}, {-3, -1, -2.5f}, {6, 4, 5}, 0.0f, 0, 5, 64, 32);
      mb.addMcBox({0, 22, 3.5f}, {0, 0, 0}, {-1.5f, -1, -1}, {3, 3, 1}, 0.0f, 0, 14, 64, 32);
      mb.addMcBox({0, 23, 5}, {0, 0, 0}, {-0.5f, -1, -0.5f}, {1, 2, 1}, 0.0f, 0, 18, 64, 32);
    } else {
      const float sx[7] = {3, 4, 6, 3, 2, 2, 1};
      const float sy[7] = {2, 3, 4, 3, 2, 1, 1};
      const float sz[7] = {2, 2, 3, 3, 3, 2, 2};
      float z = -5.5f;
      for (int i = 0; i < 7; ++i) {
        mb.addMcBox({0, 24 - sy[i], z}, {0, 0, 0}, {-sx[i] * 0.5f, 0, -sz[i] * 0.5f},
                    {sx[i], sy[i], sz[i]}, 0.0f, 0, static_cast<float>(i * 4), 64, 32);
        z += sz[i];
      }
    }
  });
}

inline uint32_t buildPhantomTpl(TemplateLibrary& lib) {
  return lib.getOrBuild("phantom", [](MeshBuilder& mb) {
    mb.addMcBox({0, 20, -6}, {0, 0, 0}, {-3.5f, -1.5f, -5}, {7, 3, 5}, 0.0f, 0, 0, 64, 64);
    mb.addMcBox({0, 19, 0}, {0, 0, 0}, {-2.5f, -1.5f, -6}, {5, 3, 9}, 0.0f, 0, 8, 64, 64);
    mb.addMcBox({0, 19, 3}, {0, 0, 0}, {-1.5f, -1, 0}, {3, 2, 6}, 0.0f, 3, 20, 64, 64);
    mb.addMcBox({0, 19, 9}, {0, 0, 0}, {-0.5f, -0.5f, 0}, {1, 1, 6}, 0.0f, 4, 29, 64, 64);
    mb.addMcBox({-2.5f, 18, -5}, {0, 0, -10}, {-6, 0, 0}, {6, 2, 9}, 0.0f, 23, 12, 64, 64);
    mb.addMcBox({-8.5f, 18, -5}, {0, 0, -25}, {-13, 0, 0}, {13, 1, 9}, 0.0f, 16, 24, 64, 64);
    mb.addMcBox({2.5f, 18, -5}, {0, 0, 10}, {0, 0, 0}, {6, 2, 9}, 0.0f, 23, 12, 64, 64, true);
    mb.addMcBox({8.5f, 18, -5}, {0, 0, 25}, {0, 0, 0}, {13, 1, 9}, 0.0f, 16, 24, 64, 64, true);
  });
}

inline uint32_t buildAllayVexTpl(TemplateLibrary& lib) {
  return lib.getOrBuild("allay_vex", [](MeshBuilder& mb) {
    mb.addMcBox({0, 14, 0}, {0, 0, 0}, {-2.5f, -5, -2.5f}, {5, 5, 5}, 0.0f, 0, 0, 32, 32);
    mb.addMcBox({0, 14, 0}, {0, 0, 0}, {-1.5f, 0, -1}, {3, 4, 2}, 0.0f, 0, 10, 32, 32);
    mb.addMcBox({0, 18, 0}, {0, 0, 0}, {-1.5f, 0, -1}, {3, 5, 2}, 0.0f, 0, 16, 32, 32);
    mb.addMcBox({-2, 14, 0}, {0, 0, 15}, {-1, 0, -1}, {1, 4, 2}, 0.0f, 23, 0, 32, 32);
    mb.addMcBox({2, 14, 0}, {0, 0, -15}, {0, 0, -1}, {1, 4, 2}, 0.0f, 23, 6, 32, 32);
    mb.addMcBox({-0.5f, 15, 1}, {0, 40, 0}, {0, 0, 0}, {0.2f, 5, 8}, 0.0f, 16, 14, 32, 32);
    mb.addMcBox({0.5f, 15, 1}, {0, -40, 0}, {0, 0, 0}, {0.2f, 5, 8}, 0.0f, 16, 14, 32, 32);
  });
}

inline uint32_t buildWardenTpl(TemplateLibrary& lib) {
  return lib.getOrBuild("warden", [](MeshBuilder& mb) {
    mb.addMcBox({0, -10, 0}, {0, 0, 0}, {-8, -16, -5}, {16, 16, 10}, 0.0f, 0, 32, 128, 128);
    mb.addMcBox({-8, -22, 0}, {0, 0, 0}, {-16, -6, 0}, {16, 16, 0.2f}, 0.0f, 52, 32, 128, 128);
    mb.addMcBox({8, -22, 0}, {0, 0, 0}, {0, -6, 0}, {16, 16, 0.2f}, 0.0f, 58, 0, 128, 128);
    mb.addMcBox({0, -10, 0}, {0, 0, 0}, {-9, 0, -4}, {18, 21, 11}, 0.0f, 0, 0, 128, 128);
    mb.addMcBox({-13, -8, 1}, {0, 0, 0}, {-4, 0, -4}, {8, 28, 8}, 0.0f, 44, 50, 128, 128);
    mb.addMcBox({13, -8, 1}, {0, 0, 0}, {-4, 0, -4}, {8, 28, 8}, 0.0f, 0, 58, 128, 128);
    mb.addMcBox({-5.9f, 11, 0}, {0, 0, 0}, {-3.1f, 0, -3}, {6, 13, 6}, 0.0f, 76, 48, 128, 128);
    mb.addMcBox({5.9f, 11, 0}, {0, 0, 0}, {-2.9f, 0, -3}, {6, 13, 6}, 0.0f, 76, 76, 128, 128);
  });
}

inline uint32_t buildWitherTpl(TemplateLibrary& lib) {
  return lib.getOrBuild("wither", [](MeshBuilder& mb) {
    mb.addMcBox({0, 0, 0}, {0, 0, 0}, {-4, -4, -4}, {8, 8, 8}, 0.0f, 0, 0, 64, 64);
    mb.addMcBox({-8, 4, 0}, {0, 0, 0}, {-3, -3, -3}, {6, 6, 6}, 0.0f, 32, 0, 64, 64);
    mb.addMcBox({8, 4, 0}, {0, 0, 0}, {-3, -3, -3}, {6, 6, 6}, 0.0f, 32, 0, 64, 64);
    mb.addMcBox({0, 3, 0}, {0, 0, 0}, {-10, 0, -0.5f}, {20, 3, 3}, 0.0f, 0, 16, 64, 64);
    mb.addMcBox({0, 6, 0}, {15, 0, 0}, {-1.5f, 0, -0.5f}, {3, 12, 3}, 0.0f, 0, 22, 64, 64);
    mb.addMcBox({0, 8, 0}, {15, 0, 0}, {-5.5f, 0, -0.5f}, {11, 2, 2}, 0.0f, 24, 22, 64, 64);
    mb.addMcBox({0, 11, 0}, {15, 0, 0}, {-5.5f, 0, -0.5f}, {11, 2, 2}, 0.0f, 24, 22, 64, 64);
    mb.addMcBox({0, 14, 0}, {15, 0, 0}, {-5.5f, 0, -0.5f}, {11, 2, 2}, 0.0f, 24, 22, 64, 64);
    mb.addMcBox({0, 17, 3}, {40, 0, 0}, {-1.5f, 0, -0.5f}, {3, 6, 3}, 0.0f, 12, 22, 64, 64);
  });
}

inline uint32_t buildEnderDragonTpl(TemplateLibrary& lib) {
  return lib.getOrBuild("ender_dragon", [](MeshBuilder& mb) {
    // Iconic Ender Dragon silhouette (256x256 dragon.png)
    mb.addMcBox({0, 4, 8}, {0, 0, 0}, {-12, 0, -16}, {24, 24, 64}, 0.0f, 0, 0, 256, 256);
    // Neck + Head + Snout
    mb.addMcBox({0, 10, -24}, {0, 0, 0}, {-5, -5, -16}, {10, 10, 24}, 0.0f, 192, 104, 256, 256);
    mb.addMcBox({0, 10, -48}, {0, 0, 0}, {-8, -8, -10}, {16, 16, 16}, 0.0f, 112, 30, 256, 256);
    mb.addMcBox({0, 10, -48}, {0, 0, 0}, {-6, -1, -24}, {12, 5, 16}, 0.0f, 176, 44, 256, 256);
    mb.addMcBox({0, 10, -48}, {0, 0, 0}, {-6, 4, -24}, {12, 4, 16}, 0.0f, 176, 65, 256, 256);
    // Tail segments
    mb.addMcBox({0, 12, 56}, {0, 0, 0}, {-5, -5, 0}, {10, 10, 40}, 0.0f, 192, 104, 256, 256);
    mb.addMcBox({0, 12, 96}, {0, 0, 0}, {-4, -4, 0}, {8, 8, 40}, 0.0f, 192, 104, 256, 256);
    // Wings (spread majestically)
    mb.addMcBox({-12, 5, 2}, {0, 0, 15}, {-56, -4, -4}, {56, 8, 8}, 0.0f, 112, 88, 256, 256);
    mb.addMcBox({-12, 5, 2}, {0, 0, 15}, {-56, 0, 2}, {56, 0.5f, 56}, 0.0f, -56, 88, 256, 256);
    mb.addMcBox({12, 5, 2}, {0, 0, -15}, {0, -4, -4}, {56, 8, 8}, 0.0f, 112, 88, 256, 256, true);
    mb.addMcBox({12, 5, 2}, {0, 0, -15}, {0, 0, 2}, {56, 0.5f, 56}, 0.0f, -56, 88, 256, 256, true);
  });
}

inline uint32_t buildEndCrystalTpl(TemplateLibrary& lib) {
  return lib.getOrBuild("end_crystal", [](MeshBuilder& mb) {
    // Bedrock base + double rotated crystal core (128x64 -> standard 64x32 coords)
    mb.addMcBox({0, 22, 0}, {0, 0, 0}, {-6, -2, -6}, {12, 4, 12}, 0.0f, 0, 16, 64, 32);
    mb.addMcBox({0, 8, 0}, {45, 45, 0}, {-4, -4, -4}, {8, 8, 8}, 0.0f, 32, 0, 64, 32);
    mb.addMcBox({0, 8, 0}, {35, 20, 45}, {-5.5f, -5.5f, -5.5f}, {11, 11, 11}, 0.0f, 0, 0, 64, 32);
  });
}

inline uint32_t buildArrowTpl(TemplateLibrary& lib) {
  return lib.getOrBuild("arrow", [](MeshBuilder& mb) {
    mb.addMcBox({0, 20, 0}, {0, 0, 0}, {-0.5f, -2.5f, -8}, {0.2f, 5, 16}, 0.0f, 0, 0, 32, 32);
    mb.addMcBox({0, 20, 0}, {0, 0, 90}, {-0.5f, -2.5f, -8}, {0.2f, 5, 16}, 0.0f, 0, 0, 32, 32);
  });
}

inline uint32_t buildTridentTpl(TemplateLibrary& lib) {
  return lib.getOrBuild("trident", [](MeshBuilder& mb) {
    mb.addMcBox({0, 10, 0}, {0, 0, 0}, {-0.5f, -10, -0.5f}, {1, 24, 1}, 0.0f, 0, 6, 32, 32);
    mb.addMcBox({0, 10, 0}, {0, 0, 0}, {-2.5f, -12, -0.5f}, {5, 2, 1}, 0.0f, 4, 0, 32, 32);
    mb.addMcBox({0, 10, 0}, {0, 0, 0}, {-2.5f, -16, -0.5f}, {1, 4, 1}, 0.0f, 4, 3, 32, 32);
    mb.addMcBox({0, 10, 0}, {0, 0, 0}, {-0.5f, -17, -0.5f}, {1, 5, 1}, 0.0f, 0, 0, 32, 32);
    mb.addMcBox({0, 10, 0}, {0, 0, 0}, {1.5f, -16, -0.5f}, {1, 4, 1}, 0.0f, 4, 3, 32, 32);
  });
}

inline uint32_t buildEvokerFangsTpl(TemplateLibrary& lib) {
  return lib.getOrBuild("evoker_fangs", [](MeshBuilder& mb) {
    mb.addMcBox({0, 18, 0}, {0, 0, 0}, {-5, 0, -5}, {10, 6, 10}, 0.0f, 0, 0, 64, 32);
    mb.addMcBox({-1.5f, 18, 0}, {0, 0, -15}, {-2, -12, -3}, {4, 12, 6}, 0.0f, 40, 0, 64, 32);
    mb.addMcBox({1.5f, 18, 0}, {0, 0, 15}, {-2, -12, -3}, {4, 12, 6}, 0.0f, 40, 0, 64, 32);
  });
}

inline uint32_t buildSmallCubeTpl(TemplateLibrary& lib, const std::string& key, float halfW, float height) {
  return lib.getOrBuild(key, [=](MeshBuilder& mb) {
    mb.addLocalBox({-halfW, 0.0f, -halfW}, {halfW, height, halfW});
  });
}

inline uint32_t buildPaintingTpl(TemplateLibrary& lib) {
  return lib.getOrBuild("painting_1x1", [](MeshBuilder& mb) {
    mb.addLocalBox({-0.5f, -0.5f, -0.03125f}, {0.5f, 0.5f, 0.03125f});
  });
}

inline uint32_t buildLightningBoltTpl(TemplateLibrary& lib) {
  return lib.getOrBuild("lightning_bolt", [](MeshBuilder& mb) {
    mb.addLocalBox({-0.18f, 0.0f, -0.18f}, {0.18f, 2.5f, 0.18f});
    mb.addLocalBox({0.02f, 2.3f, -0.12f}, {0.34f, 4.8f, 0.20f});
    mb.addLocalBox({-0.25f, 4.6f, -0.15f}, {0.12f, 7.5f, 0.18f});
  });
}
