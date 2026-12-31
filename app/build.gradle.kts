plugins {
    id("com.android.application")
    id("org.jetbrains.kotlin.android")
}

val psprecompDir: String = (project.findProperty("psprecompDir") as String?) ?: ""
val nativeBuildType: String = (project.findProperty("nativeBuildType") as String?) ?: "Release"
val genOptLevel: String = (project.findProperty("genOptLevel") as String?) ?: "-O0"
val useCcache: Boolean = ((project.findProperty("useCcache") as String?) ?: "false").toBoolean()

android {
    namespace = "com.the3rdbirthday.recomp"
    compileSdk = 34
    ndkVersion = "26.3.11579264"

    defaultConfig {
        applicationId = "com.the3rdbirthday.recomp"
        minSdk = 26
        targetSdk = 34
        versionCode = 1
        versionName = "0.1.0"

        ndk {
            // Strictly target ARM64 as required (MediaTek / Mali / Snapdragon 64-bit)
            abiFilters.add("arm64-v8a")
        }

        externalNativeBuild {
            cmake {
                targets += listOf("3rdbirthday")
                cppFlags += listOf(
                    "-std=c++20",
                    "-fexceptions",
                    "-frtti",
                    "-Wall",
                    "-Wextra",
                    "-Wno-unused-parameter"
                )
                val cmakeArgs = mutableListOf(
                    "-DANDROID_STL=c++_shared",
                    "-DANDROID_ARM_NEON=TRUE",
                    "-DCMAKE_BUILD_TYPE=$nativeBuildType",
                    "-DT3B_GEN_OPT_LEVEL=$genOptLevel",
                    "-DPSPRECOMP_DIR=$psprecompDir"
                )
                if (useCcache) {
                    cmakeArgs += "-DCMAKE_CXX_COMPILER_LAUNCHER=ccache"
                }
                arguments += cmakeArgs
            }
        }
    }

    buildTypes {
        release {
            isMinifyEnabled = false
            proguardFiles(
                getDefaultProguardFile("proguard-android-optimize.txt"),
                "proguard-rules.pro"
            )
            signingConfig = signingConfigs.getByName("debug")
        }
        debug {
            isDebuggable = true
        }
    }

    compileOptions {
        sourceCompatibility = JavaVersion.VERSION_17
        targetCompatibility = JavaVersion.VERSION_17
    }

    kotlinOptions {
        jvmTarget = "17"
    }

    externalNativeBuild {
        cmake {
            path = file("src/main/cpp/CMakeLists.txt")
            version = "3.22.1"
        }
    }

    packaging {
        jniLibs {
            useLegacyPackaging = true
        }
    }
}

dependencies {
    implementation("androidx.core:core-ktx:1.13.1")
    implementation("androidx.appcompat:appcompat:1.7.0")
    implementation("androidx.activity:activity-ktx:1.9.1")
}
